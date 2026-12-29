/* xsignal.h */
#ifndef XND_XSIGNAL_H
#define XND_XSIGNAL_H

#include <signal.h>
#include "compiler.h"

#define __xsignal(op, error, ...)               \
  ({ __auto_type __ret = op (__VA_ARGS__);      \
    if (__ret == error)                         \
      {                                         \
        perror (STRINGIFY (op));                \
        exit (1);                               \
      }                                         \
    __ret; })

#define xraise(sig) \
  __xsignal (raise, -1, sig)

#define xkill(pid, sig) \
  __xsignal (kill, -1, pid, sig)
#define xkillpg(pgrp, sig) \
  __xsignal (killpg, -1, pgrp, sig)

#define xsignal(sig, handler) \
  __xsignal (signal, SIG_ERR, sig, handler)
#define xsigaction(sig, act, oact) \
  __xsignal (sigaction, -1, sig, act, oact)

#define xsigaltstack(stack, ostack) \
  __xsignal (sigaltstack, -1, stack, ostack)

#define xsigpending(set) \
  __xsignal (sigpending, -1, set)
#define xsigprocmask(how, set, oset) \
  __xsignal (sigprocmask, -1, how, set, oset)

#define xsigwait(set, sig) \
  __xsignal (sigwait, -1, set, sig)

#endif /* XND_XSIGNAL_H */
