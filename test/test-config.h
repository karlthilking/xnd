/* test-config.h */
#ifndef TEST_CONFIG_H
#define TEST_CONFIG_H

#include <errno.h>
#include <stdio.h>

#ifndef XND_ROOT
# error "XND_ROOT not defined"
#endif

#ifndef TEST_BIN
# define TEST_PATH(name) XND_ROOT "/test/" name
#else
# define TEST_PATH(name) XND_ROOT "/test/" TEST_BIN "/" name
#endif

#define TEST_INPUT(name) XND_ROOT "/test/inputs/" name

#define XND_PATH(name) XND_ROOT "/" name
#define XND_LAUNCH     XND_PATH ("xnd_launch")
#define XND_RESTART    XND_PATH ("xnd_restart")
#define XND_COMMAND    XND_PATH ("xnd_command")

#define CKPT_MSG "Checkpoint complete: "

#define t_error(fmt, ...) \
  dprintf (2, fmt, ##__VA_ARGS__)
#define t_panic(fmt, ...)                       \
  do {                                          \
    t_err (fmt, ##__VA_ARGS__);                 \
    abort ();                                   \
  } while (0)

struct test_result
{
  int status;
  const char *name;
};

struct test
{
  const char *name;
  int argc;
  char *const *argv;
  char *const *prepare;
  char *const *cleanup;
};

static const struct test test_config[] =
  {
    {
      .name = "conjugate-gradient",
      .argc = 3,
      .argv = (char *const[])
      {
        TEST_PATH ("01-conjugate-gradient"),
        "-e", "15", NULL,
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "heat-diffusion",
      .argc = 5,
      .argv = (char *const[])
      {
        TEST_PATH ("02-heat-diffusion"),
        "-g", "768,768", "-t", "8", NULL,
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "nbody",
      .argc = 5,
      .argv = (char *const[])
      {
        TEST_PATH ("03-nbody"),
        "-s", "25000", "-n", "2048",
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "jacobi",
      .argc = 3,
      .argv = (char *const[])
      {
        TEST_PATH ("04-jacobi"),
        "-i", "20000",
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "spectral-pde",
      .argc = 2,
      .argv = (char *const[])
      {
        "/opt/homebrew/bin/python3",
        TEST_PATH ("05-spectral-pde.py"),
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "nas-lu-c",
      .argc = 1,
      .argv = (char *const[])
      {
        TEST_PATH ("lu.C.x"), },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "nas-bt-c",
      .argc = 1,
      .argv = (char *const[])
      {
        TEST_PATH ("bt.C.x"),
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "nas-cg-c",
      .argc = 1,
      .argv = (char *const[])
      {
        TEST_PATH ("cg.C.x"),
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "openssl-enc",
      .argc = 10,
      .argv = (char *const[])
      {
        "/usr/bin/openssl", "enc", "-aes-256-cbc", "pbkdf2", "-k",
        "testpassword123", "-in", TEST_INPUT ("openssl-enc.in"),
        "-out", "/dev/null",
      },
      .prepare = (char *const[])
      {
        "dd", "if=/dev/urandom", "of=" TEST_INPUT ("openssl-enc.in"),
        "bs=1g", "count=10", NULL,
      },
      .cleanup = (char *const[])
      {
        "rm", "-f", TEST_INPUT ("openssl-enc.in"), NULL,
      },
    },
    {
      .name = "swift-await",
      .argc = 1,
      .argv = (char *const[])
      {
        TEST_PATH ("06-swift-await"),
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "swift-task-sleep",
      .argc = 1,
      .argv = (char *const[])
      {
        TEST_PATH ("07-swift-task-sleep"),
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "dispatch-apply",
      .argc = 1,
      .argv = (char *const[])
      {
        TEST_PATH ("08-dispatch-apply"),
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "workq-kevent-qos",
      .argc = 5,
      .argv = (char *const[])
      {
        TEST_PATH ("09-workq-kevent"),
        "--kevent-function", "kevent_qos", "--iterations", "5000",
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "workq-kevent64",
      .argc = 5,
      .argv = (char *const[])
      {
        TEST_PATH ("09-workq-kevent"),
        "--kevent-function", "kevent64", "--iterations", "5000",
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "sigsuspend",
      .argc = 2,
      .argv = (char *const[])
      {
        TEST_PATH ("10-sigsuspend"), "7500000",
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "cpp-async",
      .argc = 3,
      .argv = (char *const[])
      {
        TEST_PATH ("11-cpp-async"), "-i", "100",
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "haskell-collatz",
      .argc = 1,
      .argv = (char *const[])
      {
        TEST_PATH ("12-haskell-collatz"),
      },
      .prepare = NULL,
      .cleanup = NULL,
    },
    {
      .name = "gzip-random",
      .argc = 3,
      .argv = (char *const[])
      {
        "gzip", "--best", TEST_INPUT ("gzip-random.in"),
      },
      .prepare = (char *const[])
      {
        "dd", "if=/dev/urandom", "of=" TEST_INPUT ("gzip-random.in"),
        "bs=1g", "count=2", NULL,
      },
      .cleanup = (char *const[])
      {
        "rm", "-f", TEST_INPUT ("gzip-random.in"),
        TEST_INPUT ("gzip-random.in.gz"), NULL,
      },
    },
  };

#endif /* TEST_CONFIG_H */
