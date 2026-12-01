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
extern struct sleeplock namespace_lock;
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
static uint64
do_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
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

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

uint64
sys_link(void)
{
  uint64 ret;

  acquiresleep(&namespace_lock);
  ret = do_link();
  releasesleep(&namespace_lock);

  return ret;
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

static uint64
do_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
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

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}


uint64
sys_unlink(void)
{
  uint64 ret;

  acquiresleep(&namespace_lock);
  ret = do_unlink();
  releasesleep(&namespace_lock);

  return ret;
}

static struct inode *
create(char *path, short type, short major, short minor)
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

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

static uint64
do_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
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
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->append = (omode & O_APPEND) != 0;


  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_open(void)
{
  uint64 ret;

  acquiresleep(&namespace_lock);
  ret = do_open();
  releasesleep(&namespace_lock);

  return ret;
}

static uint64
do_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mkdir(void)
{
  uint64 ret;

  acquiresleep(&namespace_lock);
  ret = do_mkdir();
  releasesleep(&namespace_lock);

  return ret;
}

static uint64
do_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  uint64 ret;

  acquiresleep(&namespace_lock);
  ret = do_mknod();
  releasesleep(&namespace_lock);

  return ret;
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

// Check whether dp is inside the subtree rooted at src.
// The namespace lock must be held.
static int
rename_subtree(struct inode *src, struct inode *dp)
{
  struct inode *cur = idup(dp);
  struct inode *parent;

  while (1) {
    // Found the source directory in the ancestor chain.
    if (cur == src) {
      iput(cur);
      return 1;
    }

    ilock(cur);

    // Reached the root directory.
    if (cur->inum == ROOTINO) {
      iunlockput(cur);
      return 0;
    }

    parent = dirlookup(cur, "..", 0);
    iunlockput(cur);

    // Invalid parent: conservatively reject the move.
    if (parent == 0)
      return 1;

    cur = parent;
  }
}

static uint64
do_rename(void)
{
  char old[MAXPATH], new[MAXPATH];
  char oldname[DIRSIZ], newname[DIRSIZ];

  struct inode *odp = 0, *ndp = 0;
  struct inode *ip = 0, *dst = 0;
  struct inode *parent = 0;
  struct dirent de;

  uint off, dstoff, parentoff;
  int ret = -1;
  int isdir;
  int cross;

  if (argstr(0, old, MAXPATH) < 0 ||
      argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();

  odp = nameiparent(old, oldname);
  if (odp == 0)
    goto done;

  ndp = nameiparent(new, newname);
  if (ndp == 0)
    goto done;

  // Reject "." and "..".
  if (namecmp(oldname, ".") == 0 ||
      namecmp(oldname, "..") == 0 ||
      namecmp(newname, ".") == 0 ||
      namecmp(newname, "..") == 0)
    goto done;

  if (odp->dev != ndp->dev)
    goto done;

  cross = (odp != ndp);

  // Resolve the source before locking both parents.
  ilock(odp);
  ip = dirlookup(odp, oldname, &off);
  iunlock(odp);

  if (ip == 0)
    goto done;

  if (ip == odp || ip == ndp)
    goto done;

  ilock(ip);
  isdir = (ip->type == T_DIR);
  iunlock(ip);

  // Prevent moving a directory into its own subtree.
  if (isdir && rename_subtree(ip, ndp))
    goto done;

  // Namespace lock guarantees that directory entries
  // cannot change between lookup and this point.
  ilock(odp);

  if (cross)
    ilock(ndp);

  if (odp->nlink == 0 || ndp->nlink == 0)
    goto unlock_parents;

  ilock(ip);

  if (ip->nlink < 1)
    goto unlock_source;

  // Resolve destination.
  dst = dirlookup(ndp, newname, &dstoff);

  // Same inode: successful no-op.
  if (dst == ip) {
    ret = 0;
    goto unlock_source;
  }

  // Avoid recursive locking.
  if (dst == odp || dst == ndp)
    goto unlock_source;

  if (dst != 0) {
    ilock(dst);

    // Cannot replace a directory with a file or vice versa.
    if ((dst->type == T_DIR) != isdir)
      goto unlock_dst;

    if (dst->nlink < 1)
      goto unlock_dst;

    // Can only replace empty directories.
    if (isdir && !isdirempty(dst))
      goto unlock_dst;
  }

  // A cross-directory move without replacement adds
  // one directory link to the new parent.
  if (isdir && cross && dst == 0 &&
      ndp->nlink >= NLINK_MAX)
    goto unlock_dst;

  // Locate the existing ".." entry before making changes.
  if (isdir && cross) {
    parent = dirlookup(ip, "..", &parentoff);

    if (parent != odp)
      goto unlock_dst;
  }

  // All semantic checks are complete.

  if (dst != 0) {
    // Overwrite existing destination entry.
    memset(&de, 0, sizeof(de));
    de.inum = ip->inum;
    strncpy(de.name, newname, DIRSIZ);

    if (writei(ndp, 0, (uint64)&de,
               dstoff, sizeof(de)) != sizeof(de))
      panic("rename: destination write");

  } else if (!cross) {
    // Same-directory rename without replacement.
    memset(&de, 0, sizeof(de));
    de.inum = ip->inum;
    strncpy(de.name, newname, DIRSIZ);

    if (writei(odp, 0, (uint64)&de,
               off, sizeof(de)) != sizeof(de))
      panic("rename: entry write");

    ret = 0;
    goto unlock_dst;

  } else {
    // Create destination before removing source.
    if (dirlink(ndp, newname, ip->inum) < 0)
      goto unlock_dst;
  }

  // Remove original directory entry.
  memset(&de, 0, sizeof(de));

  if (writei(odp, 0, (uint64)&de,
             off, sizeof(de)) != sizeof(de))
    panic("rename: source write");

  // Update ".." and parent link counts.
  if (isdir && cross) {
    memset(&de, 0, sizeof(de));
    de.inum = ndp->inum;
    strncpy(de.name, "..", DIRSIZ);

    if (writei(ip, 0, (uint64)&de,
               parentoff, sizeof(de)) != sizeof(de))
      panic("rename: parent write");

    odp->nlink--;

    // Replacing a directory produces no net increase
    // in the destination parent's link count.
    if (dst == 0)
      ndp->nlink++;

    iupdate(odp);
    iupdate(ndp);
  }

  // Account for the replaced inode.
  if (dst != 0) {
    dst->nlink--;
    iupdate(dst);

    // Two directories in the same parent become one.
    if (isdir && !cross) {
      odp->nlink--;
      iupdate(odp);
    }
  }

  ret = 0;

unlock_dst:
  if (dst)
    iunlock(dst);

unlock_source:
  iunlock(ip);

unlock_parents:
  if (cross)
    iunlock(ndp);

  iunlock(odp);

done:
  if (parent)
    iput(parent);

  if (dst)
    iput(dst);

  if (ip)
    iput(ip);

  if (ndp)
    iput(ndp);

  if (odp)
    iput(odp);

  end_op();
  return ret;
}

uint64
sys_rename(void)
{
  uint64 ret;

  acquiresleep(&namespace_lock);
  ret = do_rename();
  releasesleep(&namespace_lock);

  return ret;
}
