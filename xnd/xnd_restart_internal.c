/* xnd_restart_internal.c */
#include <ucontext.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <err.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <ucontext.h>
#include <sys/mman.h>

#include "xnd.h"
#include "readckpt.h"
#include "pac.h"
#include "vm-restore.h"
#include "shared_cache.h"
#include "util/io.h"
#include "pid/pid.h"
#include "syscall.h"
#include "platform/ucontext/ucontext.h"
#include "common/compiler.h"

#ifndef XND_RESTART_STACK_ADDR
# error "XND_RESTART_STACK_ADDR must be defined"
#endif
#ifndef XND_RESTART_STACK_SIZE
# error "XND_RESTART_STACK_SIZE must be defined"
#endif

#define RESTART_PAUSE_WHILE(expr)                                   \
  ((void)                                                           \
   ({                                                               \
     if (expr)                                                      \
       {                                                            \
         printf ("[%d] Pausing in %s\n", getpid (), __func__);      \
         while (expr);                                              \
       }                                                            \
   }))

static void restart (int) __noreturn __noinline;
static void jump (int) __noreturn;

static bool restart_pause = false;

static volatile mach_vm_address_t rst_stackaddr = XND_RESTART_STACK_ADDR;
static volatile mach_vm_size_t rst_stacksize = XND_RESTART_STACK_SIZE;

static void
restart (int fd)
{
  int ret;
  ssize_t bytes;
  ucontext_t uctx;
  struct xnd_ckpt_header header;

  if (xnd_vm_mark_restart_regions () != 0)
    xnd_warn ("Failed to mark restart memory regions\n");

  bytes = sys_readall (fd, &header, sizeof (header));
  if (bytes != sizeof (header))
    {
      xnd_error ("Failed to read checkpoint header\n");
      exit (XND_EXIT_FAILURE);
    }

  if (memcmp (header.magic, XND_HDR_MAGIC, XND_HDR_MAGIC_LEN) != 0)
    {
      xnd_error ("Invalid checkpoint header magic bytes\n");
      exit (XND_EXIT_FAILURE);
    }

  /* For debugging */
  RESTART_PAUSE_WHILE (restart_pause == true);

  ret = read_ckpt (fd, &header, &uctx);
  if (ret < 0)
    {
      xnd_error ("Failed to read checkpoint file\n");
      exit (XND_EXIT_FAILURE);
    }

  ptrauth_resign_frames ((uint64_t *) get_ucontext_fp (&uctx));
  xnd_setcontext (&uctx);

  /* xnd_setcontext should not return. */
  xnd_error ("xnd_setcontext returned\n");
  unreachable ();
}

/* Map temporary stack for use during restore, switch to restart stack,
   and call restart routine. */
static void
jump (int fd)
{
  long sp;
  kern_return_t kr;
  mach_vm_address_t addr = rst_stackaddr;

  kr = mach_vm_map (mach_task_self (), &addr, rst_stacksize, 0,
                    VM_FLAGS_FIXED | VM_FLAGS_PURGABLE
                    | VM_MAKE_TAG (XND_VM_USER_TAG),
                    MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_DEFAULT,
                    VM_PROT_ALL, VM_INHERIT_NONE);

  if (kr != KERN_SUCCESS)
    {
      xnd_error ("mach_vm_map: %s\n", mach_error_string (kr));
      exit (XND_EXIT_FAILURE);
    }
  if (__xnd_unlikely (addr != rst_stackaddr))
    {
      xnd_error ("Unexpected restart stack address: 0x%llx\n", addr);
      exit (XND_EXIT_FAILURE);
    }

  sp = (long) (addr + rst_stacksize);
  register long x0 __asm ("x0") = (long) fd;
  register long x16 __asm ("x16") = (long) restart;

  /* Switch to temporary stack and call restart (fd). */
  __asm volatile ("mov    sp, %[sp] \n"
                  "blr    x16       \n"
                  :
                  : [sp] "r" (sp), "r" (x0), "r" (x16));

  /* restart (fd) should not return. */
  xnd_panic ("Failed to call restart (fd)\n");
  unreachable ();
}

__noreturn
int
main (int argc, char *argv[])
{
  int c, fd;
  const char *ckpt_file = NULL;
  const struct xnd_error_ops ops =
    {
      .vdprintf = xnd_vdprintf,
      .vsnprintf = xnd_vsnprintf,
    };

  /* Restored memory replaces libc state, so only use stack-based
     routines to report errors. */
  xnd_error_set_io (&ops);

  while ((c = getopt (argc, argv, "pc:")) != -1)
    switch (c)
      {
      case 'p':
        restart_pause = true;
        break;
      case 'c':
        ckpt_file = optarg;
        break;
      case '?':
        exit (XND_EXIT_FAILURE);
      default:
        xnd_error ("Unrecognized option: -%c\n", c);
        exit (XND_EXIT_FAILURE);
      }

  if (ckpt_file == NULL)
    {
      xnd_error ("Checkpoint file missing\n");
      exit (XND_EXIT_FAILURE);
    }

  if ((fd = open (ckpt_file, O_RDONLY)) < 0)
    {
      xnd_error ("open %s: %s\n", ckpt_file, strerror (errno));
      exit (XND_EXIT_FAILURE);
    }

  xnd_printf ("Restarting from %s (pid %d)\n", ckpt_file, getpid ());
  jump (fd);

  unreachable ();
}
