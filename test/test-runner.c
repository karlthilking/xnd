/* test-runner.c */
#include <assert.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

#include "common/compiler.h"
#include "common/time.h"
#include "common/xalloc.h"
#include "common/xpty.h"
#include "common/xsignal.h"
#include "common/xthread.h"
#include "common/xunistd.h"
#include "test-config.h"

#define t_err(fmt, ...) \
  fprintf (stderr, fmt, ##__VA_ARGS__)
#define t_err_sys(fmt, ...) \
  t_err (fmt ": %s\n", ##__VA_ARGS__, strerror (errno))
#define t_panic_sys(fmt, ...) \
  do { t_err_sys (fmt, ##__VA_ARGS__); abort (); } while (0)

static void ss_printf (const char *, ...);
static void sig_raise (int);
static void sig_catch (int);
static void sig_setup (int);

static ssize_t read_line (int, char **, size_t *);
static int cleardir (const char *);

static int subprocess_run (char *const argv[]);

static const struct test *test_lookup (const char *);
static int test_prepare (const struct test *);
static int test_cleanup (const struct test *);
static void test_drain_pty (void);
static void *test_ckpt_dir (void *);
static char *test_ckpt (const struct test *);
static void test_kill (void);
static int test_wait (void);
static void test_launch (const struct test *);
static void test_restart (char *);
static int test_verify (const struct test *);

static void test_list (void);
static void usage (const char *);

extern char **environ;

static int test_mfd = -1;
static pid_t test_pid = -1;
static int test_interval = 10;
static int test_iterations = 5;
static bool test_use_zlib = false;

static char *
iota (int n, char buf[static 12])
{
  int rem;
  bool neg;
  char *p = buf + 12;

  *--p = '\x00';
  if ((neg = (n < 0), neg))
    /* Doesn't handle n = INT_MIN. */
    n = -n;
  if (n != 0)
    {
      do
        {
          rem = n % 10;
          *--p = '0' + rem;
        }
      while ((n /= 10) > 0);
    }
  else
    *--p = '0';

  if (neg)
    *--p = '-';

  return p;
}

/* Only handles %d and %s. */
static void
ss_printf (const char *fmt, ...)
{
  int c;
  va_list ap;
  const char *ptr = fmt;

  va_start (ap, fmt);
  while ((c = *ptr++) != '\x00')
    {
      if (c != '%')
        {
          write (STDOUT_FILENO, &c, 1);
          continue;
        }
      switch ((c = *ptr++))
        {
        case 'd':
          {
            int n;
            char buf[12];
            char *s;

            n = va_arg (ap, int);
            s = iota (n, buf);
            write (STDOUT_FILENO, s, strlen (s));
            break;
          }
        case 's':
          {
            const char *s;

            s = va_arg (ap, const char *);
            write (STDOUT_FILENO, s, strlen (s));
            break;
          }
        default:
          write (STDOUT_FILENO, &c, 1);
          break;
        }
    }
  va_end (ap);
}

static void
sig_raise (int sig)
{
  sigset_t mask, omask;
  struct sigaction act, oact;

  sigemptyset (&mask);
  sigaddset (&mask, sig);
  xpthread_sigmask (SIG_UNBLOCK, &mask, &omask);

  sigemptyset (&act.sa_mask);
  act.sa_flags = 0;
  act.sa_handler = SIG_DFL;
  xsigaction (sig, &act, &oact);

  xpthread_kill (pthread_self (), sig);

  /* If the signal did not terminate the process, restore the previous
     signal disposition and signal mask. */
  xsigaction (sig, &oact, NULL);
  xpthread_sigmask (SIG_SETMASK, &omask, NULL);
}

static void
sig_catch (int sig)
{
  int status, ssig;
  pid_t killed, pgrp;

  if ((pgrp = getpgid (test_pid)) != -1)
    {
      ssig = sig == SIGTSTP ? SIGSTOP : sig;
      switch (ssig)
        {
        case SIGSTOP:
          ss_printf ("\nSending SIGSTOP to process group %d\n", pgrp);
          break;
        case SIGINT:
          ss_printf ("\nSending SIGINT to process group %d\n", pgrp);
          break;
        case SIGQUIT:
          ss_printf ("\nSending SIGQUIT to process group %d\n", pgrp);
          break;
        case SIGTERM:
          ss_printf ("\nSending SIGTERM to process group %d\n", pgrp);
          break;
        default:
          break;
        }

      if (killpg (pgrp, ssig) < 0 && errno != ESRCH)
        {
          t_err_sys ("killpg");
          abort ();
        }
      do
        {
          killed = waitpid (test_pid, &status, WUNTRACED | WNOHANG);
          if (killed < 0)
            t_panic_sys ("waitpid");
          else if (killed == 0)
            test_drain_pty ();
        }
      while (killed != test_pid);

      if (WIFEXITED (status))
        _exit (WEXITSTATUS (status));
      else if (WIFSIGNALED (status))
        sig_raise (sig);
      else if (WIFSTOPPED (status))
        {
          kill (getpid (), SIGSTOP);
          ss_printf ("Sending SIGCONT to process group %d\n", pgrp);
          xkillpg (pgrp, SIGCONT);
        }
    }
}

static void
sig_setup (int sig)
{
  struct sigaction act;

  sigfillset (&act.sa_mask);
  act.sa_flags = SA_RESTART;
  act.sa_handler = sig_catch;
  xsigaction (sig, &act, NULL);
}

static ssize_t
read_line (int fd, char **bufp, size_t *sizep)
{
  char c;
  ssize_t n;
  char *buf = *bufp;
  size_t len = 0, size = *sizep;

  if (buf == NULL)
    {
      size = 512;
      buf = xmalloc (size);
    }

  while ((n = read (fd, &c, 1)) > 0)
    {
      if (c == '\n')
        break;
      else if (len >= size)
        {
          size *= 2;
          buf = xrealloc (buf, size);
        }
      buf[len++] = c;
    }

  if (len == 0 && n <= 0)
    {
      free (buf);
      return n;
    }
  else if (len >= size)
    {
      size *= 2;
      buf = xrealloc (buf, size);
    }
  buf[len++] = '\x00';

  *bufp = buf;
  *sizep = size;
  return (ssize_t) len;
}

static int
cleardir (const char *name)
{
  int fd;
  DIR *dirp;
  struct stat st;
  struct dirent *ent;
  char buf[PATH_MAX];

  if ((dirp = opendir (name)) == NULL)
    return -1;

  fd = dirfd (dirp);
  while ((ent = readdir (dirp)) != NULL)
    {
      if (strcmp (ent->d_name, ".") == 0
          || strcmp (ent->d_name, "..") == 0)
        continue;

      xfstatat (fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW);
      if (S_ISDIR (st.st_mode))
        {
          snprintf (buf, sizeof buf, "%s/%s", name, ent->d_name);
          if (cleardir (buf) != 0)
            {
              closedir (dirp);
              return -1;
            }
        }
      else if (unlinkat (fd, ent->d_name, 0) < 0)
        {
          t_err_sys ("unlinkat");
          closedir (dirp);
          return -1;
        }
    }

  if (rmdir (name) < 0)
    {
      t_err_sys ("rmdir");
      return 0;
    }
  if (closedir (dirp) < 0)
    {
      t_err_sys ("closedir");
      return -1;
    }

  return 0;
}

static int
subprocess_run (char *const argv[])
{
  pid_t pid;
  int status;

  pid = xfork ();
  if (pid == 0)
    xexecvp (argv[0], argv);

  while (waitpid (pid, &status, 0) != pid)
    if (errno != EINTR)
      {
        t_err_sys ("waitpid %d", pid);
        return -1;
      }

  return status;
}

static const struct test *
test_lookup (const char *name)
{
  for (int i = 0; i < countof (test_config); i++)
    if (strcmp (test_config[i].name, name) == 0)
      return &test_config[i];

  return NULL;
}

static int
test_prepare (const struct test *t)
{
  int status, ret = 0;

  if (t->prepare != NULL)
    {
      printf ("(%s) Preparing test: ", t->name);
      for (int i = 0; t->prepare[i] != NULL; i++)
        {
          printf ("%s", t->prepare[i]);
          printf ("%s", t->prepare[i + 1] != NULL ? ", " : "\n");
        }
      status = subprocess_run (t->prepare);
      ret = WIFEXITED (status) && WEXITSTATUS (status) == 0 ? 0 : -1;
    }

  return ret;
}

static int
test_cleanup (const struct test *t)
{
  int status, ret = 0;

  if (t->cleanup != NULL)
    {
      printf ("(%s) Running test cleanup: ", t->name);
      for (int i = 0; t->cleanup[i] != NULL; i++)
        {
          printf ("%s", t->cleanup[i]);
          printf ("%s", t->cleanup[i + 1] != NULL ? ", " : "\n");
        }
      status = subprocess_run (t->cleanup);
      ret = WIFEXITED (status) && WEXITSTATUS (status) == 0 ? 0 : -1;
    }

  return ret;
}

static void
test_drain_pty (void)
{
  ssize_t n;
  char buf[1024];

  while ((n = read (test_mfd, buf, sizeof buf)) > 0)
    ;
}

static void *
test_ckpt_dir (void *arg)
{
  ssize_t n;
  size_t size = 0;
  char *p, *line = NULL, *ckpt_dir = NULL;

  while ((n = read_line (test_mfd, &line, &size)) > 0)
    {
      if ((p = strstr (line, CKPT_MSG)) != NULL)
        {
          if (strchr (p, '\r') != NULL)
            *strchr (p, '\r') = '\x00';
          ckpt_dir = xstrdup (p + strlen (CKPT_MSG));
          break;
        }
    }

  free (line);
  pthread_exit ((void *) ckpt_dir);
}

static char *
test_ckpt (const struct test *t)
{
  int status;
  pid_t pid;
  pthread_t thread;
  char *ckpt_dir;

  pid = xfork ();
  if (pid == 0)
    {
      xclose (test_mfd);
      xexecl (XND_COMMAND, XND_COMMAND, "--checkpoint", NULL);
    }

  /* Create a helper thread to read from the master to find the
     checkpoint directory while the main thread waits for
     'xnd_command --checkpoint' to complete. */
  xpthread_create (&thread, NULL, test_ckpt_dir, NULL);
  while (waitpid (pid, &status, 0) != pid)
    if (errno != ESRCH)
      {
        t_err_sys ("waitpid %d\n", pid);
        exit (1);
      }

  xpthread_join (thread, (void **) &ckpt_dir);
  return ckpt_dir;
}

static void
test_kill (void)
{
  pid_t pgrp;

  if ((pgrp = getpgid (test_pid)) != -1)
    if (killpg (pgrp, SIGKILL) < 0 && errno != ESRCH)
      {
        t_err_sys ("killpg");
        exit (1);
      }
}

static int
test_wait (void)
{
  int status;
  pid_t killed;

  do
    {
      killed = waitpid (test_pid, &status, WNOHANG);
      if (killed < 0)
        {
          t_err_sys ("waitpid");
          exit (1);
        }
      else if (killed == 0)
        test_drain_pty ();
    }
  while (killed != test_pid);

  return status;
}

static void
test_launch (const struct test *t)
{
  int argc, idx;
  char **argv;

  idx = test_use_zlib ? 2 : 1;
  argc = t->argc + idx;

  argv = xmalloc ((argc + 1) * sizeof (char *));
  argv[0] = XND_LAUNCH;

  if (test_use_zlib)
    argv[1] = "--use-zlib";
  for (int i = 0; i < t->argc; i++)
    argv[idx + i] = t->argv[i];

  argv[argc] = NULL;
  xexecvp (argv[0], (char *const *) argv);
}

static void
test_restart (char *ckpt_dir)
{
  char *argv[] = { XND_RESTART, ckpt_dir, NULL};
  xexecvp (argv[0], (char *const *) argv);
}

static int
test_verify (const struct test *t)
{
  int status;
  uint64_t start, elapsed;
  char *p, *root = NULL, *ckpt_dir = NULL;

  if (test_prepare (t) != 0)
    {
      t_err ("(%s) Test prepare failed\n", t->name);
      exit (1);
    }

  printf ("(%s) Test starting\n", t->name);
  test_pid = xforkpty (&test_mfd, NULL, NULL, NULL);
  if (test_pid == 0)
    test_launch (t);

  start = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);
  sleep (test_interval);

  if ((ckpt_dir = test_ckpt (t)) == NULL)
    {
      printf ("(%s) Test exited before checkpoint\n", t->name);
      status = test_wait ();
      xclose (test_mfd);
      goto out;
    }

  test_kill ();
  if ((status = test_wait (), WIFEXITED (status)))
    {
      printf ("(%s) Test exited before checkpoint\n", t->name);
      xclose (test_mfd);
      goto out;
    }

  xclose (test_mfd);
  if ((p = strrchr (ckpt_dir, '/')) != NULL)
    root = xstrndup (ckpt_dir, p - ckpt_dir);

  for (int iter = 1; iter <= test_iterations; iter++)
    {
      assert (ckpt_dir != NULL);

      test_pid = xforkpty (&test_mfd, NULL, NULL, NULL);
      if (test_pid == 0)
        test_restart (ckpt_dir);

      printf ("(%s) Iteration %d\n", t->name, iter);
      if (iter == test_iterations)
        {
          status = test_wait ();
          xclose (test_mfd);
          goto out;
        }

      free (exchange (ckpt_dir, NULL));
      sleep (test_interval);

      if ((ckpt_dir = test_ckpt (t)) == NULL)
        {
          /* Either the test exited or is currently exiting and
             disconnected from the coordinator, so xnd_command failed to
             reach the coordinator. */
          status = test_wait ();
          xclose (test_mfd);
          goto out;
        }

      test_kill ();
      if ((status = test_wait (), WIFEXITED (status)))
        {
          /* Even if the checkpoint succeeded (ckpt_dir != NULL), don't
             restart the test if it exited immediately after. */
          xclose (test_mfd);
          goto out;
        }

      xclose (test_mfd);
    }

 out:
  elapsed = clock_gettime_nsec_np (CLOCK_UPTIME_RAW) - start;

  if (ckpt_dir != NULL)
    free (ckpt_dir);
  if (root != NULL)
    {
      if (access (root, F_OK) == 0)
        if (cleardir (root) != 0)
          t_err ("Failed to remove directory: %s\n", root);
      free (root);
    }
  if (test_cleanup (t) != 0)
    {
      t_err ("(%s) Test cleanup failed\n", t->name);
      exit (1);
    }

  if (WIFEXITED (status))
    printf ("(%s) Exited %d\n", t->name, WEXITSTATUS (status));
  else
    printf ("(%s) Signaled %d\n", t->name, WTERMSIG (status));

  printf ("(%s) Total time: %llus\n\n", t->name, elapsed / NSEC_PER_SEC);
  return status;
}

static void
test_list (void)
{
  for (int i = 0; i < countof (test_config); i++)
    printf ("(%d) %s\n", i + 1, test_config[i].name);
}

static void
usage (const char *path)
{
  const char *help =
    "usage: %s [-alh] [-i interval] [-n iterations] test ...\n";

  fprintf (stderr, help, path);
}

int
main (int argc, char *argv[])
{
  int c, ntests, status = 0;
  const struct test *t;
  struct test_result *results;
  bool test_all = false;

  if (argc < 2)
    {
      usage (argv[0]);
      exit (1);
    }

  while ((c = getopt (argc, argv, "alhzi:n:")) != -1)
    switch (c)
      {
      case 'a':
        test_all = true;
        break;
      case 'l':
        test_list ();
        exit (0);
      case 'h':
        usage (argv[0]);
        exit (0);
      case 'z':
        test_use_zlib = true;
        break;
      case 'i':
        test_interval = atoi (optarg);
        break;
      case 'n':
        test_iterations = atoi (optarg);
        break;
      case '?':
      default:
        break;
      }

  argc -= optind;
  argv += optind;

  ntests = test_all ? countof (test_config) : argc;
  printf ("Running %d tests (interval %d, iterations %d)\n\n",
          ntests, test_interval, test_iterations);

  sig_setup (SIGINT);
  sig_setup (SIGQUIT);
  sig_setup (SIGTSTP);
  sig_setup (SIGTERM);

  results = xmalloc (ntests * sizeof (*results));
  if (test_all)
    for (int i = 0; i <  ntests; i++)
      {
        t = test_config + i;
        results[i].name = t->name;
        results[i].status = test_verify (t);
      }
  else
    for (int i = 0; i < ntests; i++)
      {
        if ((t = test_lookup (argv[i])) == NULL)
          {
            t_err ("Test not found: %s\n", argv[i]);
            exit (1);
          }
        results[i].name = t->name;
        results[i].status = test_verify (t);
      }

  printf ("Test summary:\n");
  for (int i = 0; i < ntests; i++)
    {
      if (WIFEXITED (results[i].status)
          && WEXITSTATUS (results[i].status) == 0)
        printf ("(%s) Test passed\n", results[i].name);
      else
        {
          printf ("(%s) Test failed\n", results[i].name);
          status = 1;
        }
    }

  free (results);
  exit (status);
}
