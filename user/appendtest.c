#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "kernel/stat.h"
#include "user/user.h"

#define LARGE_SIZE 8192
#define SMALL_SIZE 16
#define LARGE_COUNT 12
#define SMALL_COUNT 1024
#define FIRST_TAG 0xa1

struct workload {
  int size;
  int count;
};

// Static storage avoids putting a large record on xv6's one-page stack.
static uchar record[LARGE_SIZE];
static uchar seen[2][SMALL_COUNT];

static uchar
recordbyte(int writer, int sequence, int offset)
{
  if (offset == 0)
    return FIRST_TAG + writer;
  if (offset == 1)
    return sequence & 0xff;
  if (offset == 2)
    return sequence >> 8;
  // Use a period that does not divide the kernel's write chunk size.
  return (writer * 113 + sequence * 17 + offset * 23) % 251;
}

static void
write_records(char *path, int writer, struct workload work, int gate[2][2])
{
  int peer = 1 - writer;
  char ready = 1;

  close(gate[writer][0]);
  close(gate[peer][1]);
  int fd = open(path, O_WRONLY | O_APPEND);
  if (fd < 0) {
    fprintf(2, "appendtest: writer %d could not open %s\n", writer, path);
    exit(1);
  }

  // Each writer opens independently, then waits for the peer to open.
  if (write(gate[writer][1], &ready, 1) != 1 ||
      read(gate[peer][0], &ready, 1) != 1) {
    fprintf(2, "appendtest: writer %d start barrier failed\n", writer);
    exit(1);
  }
  close(gate[writer][1]);
  close(gate[peer][0]);

  for (int seq = 0; seq < work.count; seq++) {
    for (int i = 0; i < work.size; i++)
      record[i] = recordbyte(writer, seq, i);
    int n = write(fd, record, work.size);
    if (n != work.size) {
      fprintf(2, "appendtest: writer %d record %d write returned %d, expected %d\n",
              writer, seq, n, work.size);
      exit(1);
    }
  }
  exit(close(fd) < 0);
}

static int
run_writers(char *path, struct workload work[2])
{
  int gate[2][2];
  int children = 0;
  int failed = 0;

  for (int i = 0; i < 2; i++) {
    if (pipe(gate[i]) < 0) {
      if (i > 0) {
        close(gate[0][0]);
        close(gate[0][1]);
      }
      fprintf(2, "appendtest: pipe failed\n");
      return -1;
    }
  }
  for (int i = 0; i < 2; i++) {
    int pid = fork();
    if (pid == 0)
      write_records(path, i, work[i], gate);
    if (pid < 0) {
      fprintf(2, "appendtest: fork failed\n");
      failed = 1;
      break;
    }
    children++;
  }
  for (int i = 0; i < 2; i++) {
    close(gate[i][0]);
    close(gate[i][1]);
  }
  while (children-- > 0) {
    int status;
    if (wait(&status) < 0 || status != 0)
      failed = 1;
  }
  if (failed)
    fprintf(2, "appendtest: writer setup or execution failed\n");
  return failed ? -1 : 0;
}

// xv6 read can return fewer bytes than requested.
static int
read_exact(int fd, uchar *buf, int size)
{
  int total = 0;
  while (total < size) {
    int n = read(fd, buf + total, size - total);
    if (n <= 0)
      return -1;
    total += n;
  }
  return 0;
}

static int
check_records(int fd, struct workload work[2])
{
  struct stat st;
  int bytes = 0, offset = 0;
  int counts[2] = {0, 0};
  memset(seen, 0, sizeof(seen));

  for (int i = 0; i < 2; i++)
    bytes += work[i].size * work[i].count;
  if (fstat(fd, &st) < 0) {
    fprintf(2, "appendtest: fstat failed\n");
    return -1;
  }
  if (st.size != (uint64)bytes) {
    printf("FAIL size: expected %d bytes, got %lu\n", bytes, st.size);
    return -1;
  }

  while (offset < bytes) {
    if (read_exact(fd, record, 3) < 0) {
      fprintf(2, "appendtest: could not read header at byte %d\n", offset);
      return -1;
    }
    int writer = record[0] - FIRST_TAG;
    int seq = record[1] | (record[2] << 8);
    if (writer < 0 || writer >= 2 || seq >= work[writer].count ||
        work[writer].size > bytes - offset) {
      printf("FAIL invalid record header at byte %d (file size %d)\n", offset, bytes);
      return -1;
    }
    if (seen[writer][seq]) {
      printf("FAIL duplicate writer %d record %d at byte %d\n", writer, seq, offset);
      return -1;
    }
    int size = work[writer].size;
    if (read_exact(fd, record + 3, size - 3) < 0) {
      fprintf(2, "appendtest: could not read record at byte %d\n", offset);
      return -1;
    }
    for (int i = 3; i < size; i++) {
      int expected = recordbyte(writer, seq, i);
      if (record[i] != expected) {
        printf("FAIL interleaved or corrupt record: writer %d record %d starts at byte %d\n",
               writer, seq, offset);
        printf("  byte %d of %d: expected %d, got %d (file size %d)\n",
               i, size, expected, record[i], bytes);
        return -1;
      }
    }
    seen[writer][seq] = 1;
    counts[writer]++;
    offset += size;
  }

  if (counts[0] != work[0].count || counts[1] != work[1].count) {
    printf("FAIL record counts: expected %d/%d, got %d/%d\n",
           work[0].count, work[1].count, counts[0], counts[1]);
    return -1;
  }
  printf("PASS: %d/%d complete records, %d bytes\n", counts[0], counts[1], bytes);
  return 0;
}

static int
test(char *path, char *name, struct workload work[2])
{
  printf("%s: %d x %d bytes and %d x %d bytes\n",
         name, work[0].count, work[0].size, work[1].count, work[1].size);
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if (fd < 0) {
    fprintf(2, "appendtest: could not create %s\n", path);
    return -1;
  }

  int result = close(fd);
  if (result == 0 && run_writers(path, work) == 0) {
    fd = open(path, O_RDONLY);
    if (fd >= 0) {
      result = check_records(fd, work);
      if (close(fd) < 0)
        result = -1;
    } else {
      fprintf(2, "appendtest: could not reopen %s\n", path);
      result = -1;
    }
  } else {
    result = -1;
  }
  if (unlink(path) < 0) {
    fprintf(2, "appendtest: could not remove %s\n", path);
    result = -1;
  }
  return result;
}

int
main(void)
{
  char path[] = "at-0000000000";
  uint pid = getpid();
  for (int i = sizeof(path) - 2; i >= 3; i--) {
    path[i] = '0' + pid % 10;
    pid /= 10;
  }
  struct workload large_large[2] = {{LARGE_SIZE, LARGE_COUNT}, {LARGE_SIZE, LARGE_COUNT}};
  struct workload large_small[2] = {{LARGE_SIZE, LARGE_COUNT}, {SMALL_SIZE, SMALL_COUNT}};
  int large_result = test(path, "large/large", large_large);
  int mixed_result = test(path, "large/small", large_small);
  exit(large_result != 0 || mixed_result != 0);
}
