/* xpty.h */
#ifndef XND_XPTY_H
#define XND_XPTY_H

#include <errno.h>
#include <stdio.h>
#include <util.h>

#define __xpty_panic(msg) \
  do { perror (msg); exit (1); } while (0)

#define __xpty(op, ...)                         \
  ({ int __ret;                                 \
    if ((__ret = op (__VA_ARGS__)) < 0)         \
      __xpty_panic (#op);                       \
    __ret; })

#define __xopenpty(master, slave, name, termp, winp)  \
  __xpty (openpty, master, slave, name, termp, winp)
#define xlogin_tty(fd) \
  __xpty (login_tty, fd)
#define xforkpty(master, name, termp, winp) \
  __xpty (forkpty, master, name, termp, winp)

#endif /* XND_XPTY_H */
