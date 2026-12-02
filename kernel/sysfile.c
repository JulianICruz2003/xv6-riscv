//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

// Serialize directory entry and parent changes. A namespace operation
// reserves its log space before taking this lock and releases it before
// ending the transaction. Lookups still use the ordinary inode locks.
static struct sleeplock namespacelock;

void
namespaceinit(void)
{
  initsleeplock(&namespacelock, "namespace");
}

static void
begin_namespace(void)
{
  begin_op();
  acquiresleep(&namespacelock);
}

static void
end_namespace(void)
{
  releasesleep(&namespacelock);
  end_op();
}

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_namespace();
  if ((ip = namei(old)) == 0) {
    end_namespace();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_namespace();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_namespace();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // Never install a link in an orphaned directory.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_namespace();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_namespace();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_namespace();
  if ((dp = nameiparent(path, name)) == 0) {
    end_namespace();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_namespace();

  return 0;

bad:
  iunlockput(dp);
  end_namespace();
  return -1;
}

// Update an existing slot. Its directory data block is already allocated.
static void
renameentry(struct inode *dp, uint off, char *name, uint inum)
{
  struct dirent de = {0};

  if (name)
    strncpy(de.name, name, DIRSIZ);
  de.inum = inum;
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("rename: directory slot");
}

// With the namespace lock held, ".." links stay fixed during this
// walk. Take only one inode lock at a time, as in namex().
static int
renamecycle(struct inode *dp, struct inode *ip)
{
  dp = idup(dp);
  while (dp != ip && dp->inum != ROOTINO) {
    ilock(dp);
    struct inode *parent = dirlookup(dp, "..", 0);
    iunlockput(dp);
    if (!parent)
      return 1;
    dp = parent;
  }
  int cycle = dp == ip;
  iput(dp);
  return cycle;
}

uint64
sys_rename(void)
{
  char old[MAXPATH], new[MAXPATH], oname[DIRSIZ], nname[DIRSIZ];
  struct inode *odp, *ndp, *ip = 0, *tp = 0;
  uint ooff, noff, dotdotoff;
  int movingdir = 0;
  int result = -1;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_namespace();
  odp = nameiparent(old, oname);
  ndp = nameiparent(new, nname);
  if (!odp || !ndp || odp->dev != ndp->dev ||
      namecmp(oname, ".") == 0 || namecmp(oname, "..") == 0 ||
      namecmp(nname, ".") == 0 || namecmp(nname, "..") == 0)
    goto out;

  ilock(odp);
  ip = dirlookup(odp, oname, &ooff);
  iunlock(odp);
  if (!ip)
    goto out;

  if (odp != ndp) {
    ilock(ip);
    movingdir = ip->type == T_DIR;
    iunlock(ip);
    if (movingdir && renamecycle(ndp, ip))
      goto out;
  }

  // The namespace lock keeps the source slot and both parents stable.
  // Hold both parents across the edit so lookups cannot see half a move.
  ilock(odp);
  if (ndp != odp)
    ilock(ndp);
  tp = dirlookup(ndp, nname, &noff);
  if (ip == ndp || tp == odp)
    goto unlock_parents;
  if (tp == ip) {
    result = 0;
    goto unlock_parents;
  }

  ilock(ip);
  if (tp)
    ilock(tp);
  if (tp && ((ip->type == T_DIR) != (tp->type == T_DIR) ||
             (tp->type == T_DIR && !isdirempty(tp))))
    goto unlock_children;
  if (movingdir) {
    if (!tp && ndp->nlink >= NLINK_MAX)
      goto unlock_children;
    struct inode *parent = dirlookup(ip, "..", &dotdotoff);
    int valid = parent == odp;
    if (parent)
      iput(parent);
    if (!valid)
      goto unlock_children;
  }

  if (!tp && odp == ndp) {
    // A new name in the same directory can reuse the source slot.
    renameentry(odp, ooff, nname, ip->inum);
  } else {
    if (tp) {
      renameentry(ndp, noff, nname, ip->inum);
      tp->nlink--;
      iupdate(tp);
      if (tp->type == T_DIR) {
        ndp->nlink--;
        iupdate(ndp);
      }
    } else if (dirlink(ndp, nname, ip->inum) < 0) {
      goto unlock_children;
    }
    renameentry(odp, ooff, 0, 0);
  }
  if (movingdir) {
    renameentry(ip, dotdotoff, "..", ndp->inum);
    odp->nlink--;
    ndp->nlink++;
    iupdate(odp);
    iupdate(ndp);
  }
  result = 0;

unlock_children:
  if (tp)
    iunlock(tp);
  iunlock(ip);
unlock_parents:
  if (ndp != odp)
    iunlock(ndp);
  iunlock(odp);
out:
  if (tp)
    iput(tp);
  if (ip)
    iput(ip);
  if (ndp)
    iput(ndp);
  if (odp)
    iput(odp);
  end_namespace();
  return result;
}

static struct inode *
create(char *path, short type, short major, short minor, int *created)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);
  if (created)
    *created = 1;

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode, created = 0;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    acquiresleep(&namespacelock);
    ip = create(path, T_FILE, 0, 0, &created);
    releasesleep(&namespacelock);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
    f->append = (omode & O_APPEND) != 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  int truncate = (omode & O_TRUNC) && ip->type == T_FILE && !created;
  iunlock(ip);
  end_op();

  if (truncate) {
    // The open file pins ip. Finish lookup/create before waiting for
    // writers, so the wait holds neither log space nor namespace locks.
    acquiresleep(&ip->writelock);
    begin_op();
    ilock(ip);
    itrunc(ip);
    iunlock(ip);
    end_op();
    releasesleep(&ip->writelock);
  }

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_namespace();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0, 0)) == 0) {
    end_namespace();
    return -1;
  }
  iunlockput(ip);
  end_namespace();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_namespace();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor, 0)) == 0) {
    end_namespace();
    return -1;
  }
  iunlockput(ip);
  end_namespace();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}
