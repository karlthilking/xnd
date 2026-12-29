/* xnd_coord.c */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <uuid/uuid.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/select.h>

#include "xnd/xnd.h"
#include "common/time.h"
#include "common/xsignal.h"
#include "common/xthread.h"
#include "common/xunistd.h"
#include "xnd/ckptfile.h"
#include "xnd/util/io.h"
#include "xnd/util/env.h"
#include "xnd/pid/pid_table_common.h"
#include "proc_list.h"
#include "xnd_coord.h"
#include "xnd_coord_api.h"
#include "xnd_coord_common.h"

/* Timeout when waiting for the initial coordinator client to connect. */
#define COORD_INIT_CONN_TIMEOUT (5 * NSEC_PER_SEC)

static inline bool ckpt_interval_used (void);
static inline uint64_t ckpt_interval_nsec (void);
static inline pid_t creator_pid (void);
static bool proc_exited (struct proc *);
static inline pid_t coord_next_virt_pid (void);
static inline uint32_t coord_next_xnd_pid (void);

static void coord_term_handler (int);
static void coord_broadcast_msg (struct xnd_msg *);

static struct proc_list *proc_list = NULL;
static struct coord_info coord_info = { .epoch = 0,
                                        .next_virt_pid = INITIAL_VIRT_PID,
                                        .next_xnd_pid = INITIAL_XND_PID,
                                        .listen_fd = -1,
                                        .num_peers = 0,
                                        .ckpt_interval = 0 };
static struct coord_info coord_info =
  {
    .next_virt_pid = INITIAL_VIRT_PID,
    .next_xnd_pid = INITIAL_XND_PID,
    .ckpt_interval = 0,
    .num_peers = 0,
    .epoch = 0,
    .listen_sock = -1,
    .creator_pid = 0,
    .sock_dev = (dev_t) -1,
    .sock_ino = (ino_t) -1,
  };

static inline bool
ckpt_interval_used (void)
{
  return (coord_info.ckpt_interval != 0);
}

static inline uint64_t
ckpt_interval_nsec (void)
{
  return (uint64_t) coord_info.ckpt_interval * NSEC_PER_SEC;
}

static inline pid_t
creator_pid (void)
{
  return coord_info.creator_pid;
}

static bool
proc_exited (struct proc *p)
{
  int ret, flags;
  bool blocking, exited;
  char buf[1];

  ret = kill (p->real_pid, 0);
  if (ret == -1 && errno == ESRCH)
    return true;

  flags = fcntl (p->fd, F_GETFL);
  blocking = (0 == (flags & O_NONBLOCK));
  if (blocking)
    fcntl (p->fd, F_SETFL, flags | O_NONBLOCK);

  ret = recv (p->fd, buf, sizeof (buf), MSG_PEEK);
  exited = ((ret == 0) || (ret < 0 && errno == ECONNRESET));
  if (blocking)
    fcntl (p->fd, F_SETFL, flags);

  return exited;
}

void
proc_exit_callback (struct proc *p)
{
  if (p->fd != -1)
    close (p->fd);
  if (p->oob_fd != -1)
    close (p->oob_fd);

  pid_table_erase (p->virt_pid);
}

static inline pid_t
coord_next_virt_pid (void)
{
  pid_t next = coord_info.next_virt_pid++;

  if (__xnd_unlikely (pid_table_virtual_pid_exists (next)))
    {
      xnd_error ("Virtual pid already exists: %d\n", next);
      coord_exit (COORD_EXIT_FAILURE);
    }

  return next;
}

static inline u32
coord_next_xnd_pid (void)
{
  return coord_info.next_xnd_pid++;
}

void
coord_work (void)
{
  bool refresh_deadline = false;
  uint64_t now, deadline = 0, iter = 0;

  /* Set timeout for how long the coordinator will wait for the first
     client process to connect. If the timeout is exceeded, then it can be
     assumed that the initial client process aborted/exited. */
  now = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);
  deadline = now + COORD_INIT_CONN_TIMEOUT;
  do
    {
      coord_wait_for_connection ();
      if (proc_list->size != 0)
        break;
      if ((kill (creator_pid (), 0) < 0 && errno == ESRCH)
          || (clock_gettime_nsec_np (CLOCK_UPTIME_RAW) >= deadline))
        {
          xnd_error ("Coordinator timeout waiting for first client\n");
          coord_exit (COORD_EXIT_FAILURE);
        }
    }
  while (proc_list->size == 0);

  if (ckpt_interval_used ())
    {
      now = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);
      deadline = now + ckpt_interval_nsec ();
    }
  else
    deadline = 0;

  for (;;)
    {
      if (ckpt_interval_used () && refresh_deadline)
        {
          now = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);
          deadline = now + ckpt_interval_nsec ();
          refresh_deadline = false;
        }

      coord_wait_for_connection ();
      coord_wait_for_msg ();

      if (ckpt_interval_used ())
        {
          now = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);

          /* If checkpoint interval was just set via an xnd_command
             message to change the checkpoint interval, then
             ckpt_interval_used() returns true, but we need to initialize
             the deadline before using it. */
          if (deadline == 0)
            refresh_deadline = true;
          else if (now >= deadline)
            {
              coord_do_checkpoint ();
              refresh_deadline = true;
            }
        }

      if (proc_list->size > 0 && COORD_CHECK_HEARTBEAT (iter++))
        proc_list_filter (proc_list);
      if (proc_list->size == 0)
        /* Exit once all clients have exited. */
        break;
    }
}

void
coord_init (void)
{
  int fd, err;
  int sock;
  sigset_t mask, omask;
  struct stat st;
  struct sigaction act;
  struct sockaddr_un addr;

  uuid_generate (coord_info.xnd_uuid);
  coord_setup_handler (SIGINT);
  coord_setup_handler (SIGTERM);
  coord_setup_handler (SIGQUIT);

  fd = socket (AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
  /* Block SIGTERM for the duration of coord_init. */
  sigemptyset (&mask);
  sigaddset (&mask, SIGTERM);
  pthread_sigmask (SIG_BLOCK, &mask, &omask);

  /* Setup handler for SIGTERM. */
  sigfillset (&act.sa_mask);
  act.sa_flags = 0;
  act.sa_handler = coord_term_handler;
  xsigaction (SIGTERM, &act, NULL);

  if ((sock = socket (AF_UNIX, SOCK_STREAM, 0)) < 0)
    {
      xnd_error ("socket: %s\n", strerror (errno));
      coord_exit (COORD_EXIT_FAILURE);
    }

  coord_info.listen_sock = sock;

  bzero (&addr, sizeof (addr));
  addr.sun_family = AF_UNIX;
  strncpy (addr.sun_path, XND_COORD_PATH, sizeof (addr.sun_path) - 1);

  xnd_assert (access (XND_COORD_PATH, F_OK) != 0);
  if (bind (sock, (struct sockaddr *) &addr, sizeof (addr)) < 0)
    {
      xnd_error ("bind: %s\n", strerror (errno));
      coord_exit (COORD_EXIT_FAILURE);
    }

  if (stat (XND_COORD_PATH, &st) < 0)
    {
      xnd_error ("stat %s: %s\n", XND_COORD_PATH, strerror (errno));
      unlink (XND_COORD_PATH);
      coord_exit (COORD_EXIT_FAILURE);
    }

  coord_info.sock_dev = st.st_dev;
  coord_info.sock_ino = st.st_ino;

  if (listen (sock, COORD_MAX_PROC) < 0)
    {
      xnd_error ("listen: %s\n", strerror (errno));
      coord_exit (COORD_EXIT_FAILURE);
    }

  coord_info.ckpt_interval = env_get_ckpt_interval ();

  proc_list = proc_list_init ();
  pid_table_init ();
  pthread_sigmask (SIG_SETMASK, &omask, NULL);
}

void
coord_cleanup (void)
{
  struct stat st;

  if (proc_list != NULL)
    proc_list_destroy (proc_list);

  if (coord_info.listen_sock != -1)
    xclose (coord_info.listen_sock);

  if (coord_info.sock_dev != (dev_t) -1)
    if (stat (XND_COORD_PATH, &st) != -1
        && st.st_dev == coord_info.sock_dev
        && st.st_ino == coord_info.sock_ino)
      unlink (XND_COORD_PATH);
}

static void
coord_term_handler (__unused int sig)
{
  struct stat st;
  struct sigaction act;

  /* Unlink XND_COORD_PATH before re-raising SIGTERM if the device and inode
     number match the socket created in coord_init. */
  if (coord_info.sock_dev != (dev_t) -1)
    if (stat (XND_COORD_PATH, &st) != -1
        && st.st_dev == coord_info.sock_dev
        && st.st_ino == coord_info.sock_ino)
      unlink (XND_COORD_PATH);

  sigemptyset (&act.sa_mask);
  act.sa_flags = 0;
  act.sa_handler = SIG_DFL;
  sigaction (SIGTERM, &act, NULL);

  sigaddset (&act.sa_mask, SIGTERM);
  pthread_sigmask (SIG_UNBLOCK, &act.sa_mask, NULL);
  kill (getpid (), SIGTERM);

  abort ();
}

__noreturn
void
coord_exit (int status)
{
  coord_cleanup ();
  exit (status);

  unreachable ();
}

void
coord_broadcast_kill (void)
{
  struct proc *p;

  proc_foreach (p, proc_list)
    kill (p->real_pid, SIGKILL);

  coord_exit (COORD_EXIT_SUCCESS);
}

void
coord_handle_command (int fd, struct xnd_msg *msg)
{
  struct xnd_msg resp;

  xnd_assert (msg->hdr == XND_COMMAND);

  switch (msg->cmd)
    {
    case XND_CKPT_CMD:
      coord_do_checkpoint ();
      break;
    case XND_KILL_CMD:
      coord_broadcast_kill ();
      break;
    case XND_CKPT_INTERVAL_CMD:
      /*
		 * Change current checkpoint interval and return
		 * previous checkpoint interval to sender. Broadcast
		 * checkpoint interval to all participating proceses
		 * so they can update their local values of the
		 * checkpoint interval.
		 */
      resp.ckpt_interval = coord_info.ckpt_interval;
      coord_info.ckpt_interval = msg->ckpt_interval;
      coord_broadcast_msg (msg);
      break;
    default:
      xnd_warn ("invalid command: %s\n", xnd_cmd_string (msg->cmd));
      resp.hdr = XND_COORD_ACK;
      resp.ret = XND_FAILURE;
      goto out;
    }

  resp.hdr = XND_COORD_ACK;
  resp.ret = XND_SUCCESS;
out:
  xnd_assert (coord_send_msg (fd, &resp) == 0);
}

void
coord_handle_msg (int fd, struct xnd_msg *msg)
{
  pid_t pid;
  struct proc *p;
  bool error = false;
  const char *msghdr_string = xnd_msghdr_string (msg->hdr);

  switch (msg->hdr)
    {
    case XND_EXIT:
      pid = msg->real_pid;
      p = proc_list_find_by_real_pid (proc_list, pid);
      if (p == NULL)
        {
          xnd_error ("exited process not found: %d\n", pid);
          error = true;
        }
      else
        {
          proc_list_remove (proc_list, p);
        }
      break;
    case XND_VIRT_TO_REAL:
      coord_send_virt_to_real (fd, msg);
      break;
    case XND_REAL_TO_VIRT:
      coord_send_real_to_virt (fd, msg);
      break;
    default:
      xnd_error ("unexpected message: %s\n", msghdr_string);
      error = true;
      break;
    }

  if (error)
    coord_exit (COORD_EXIT_FAILURE);
}

int
coord_send_msg (int fd, struct xnd_msg *msg)
{
  ssize_t bytes;

  bytes = writeall (fd, msg, sizeof (*msg));
  if (bytes != sizeof (*msg))
    return -1;

  return 0;
}

int
coord_recv_msg (int fd, struct xnd_msg *msg)
{
  ssize_t bytes;

  bytes = readall (fd, msg, sizeof (*msg));
  if (bytes != sizeof (*msg))
    return -1;

  return 0;
}

/*
 * coord_broadcast_msg:
 *  Broadcast a message to all processes connected to the coordinator.
 *  Additionally, take responsibility for removing disconnected
 *  processes from the process list if a message send fails.
 */
static void
coord_broadcast_msg (struct xnd_msg *msg)
{
  int ret;
  struct proc *p, *next;

  proc_foreach_safe (p, next, proc_list)
    {
      ret = coord_send_msg (p->fd, msg);
      if (ret != 0)
        {
          xnd_warn ("process %d exited\n", p->real_pid);
          proc_list_remove (proc_list, p);
        }
    }
}

int
coord_release_barrier (enum coord_barrier_type type)
{
  int err;
  struct xnd_msg msg;
  enum proc_state expected, next;
  struct proc *p;

  switch (type)
    {
    case COORD_BARRIER_PRECKPT:
      msg.hdr = XND_CKPT_START;
      expected = PROC_READY_FOR_CKPT;
      next = PROC_CKPT_IN_PROGRESS;
      break;
    case COORD_BARRIER_POSTCKPT:
      {
        msg.hdr = XND_RESUME_AFTER_CKPT;
        expected = PROC_CKPT_COMPLETE;
        next = PROC_RUNNING;
        break;
      }
    case COORD_BARRIER_POSTRESTART:
      {
        msg.hdr = XND_RESUME_AFTER_RESTART;
        expected = PROC_RESTART_IN_PROGRESS;
        next = PROC_RUNNING;
        break;
      }
    default:
      coord_exit (COORD_EXIT_FAILURE);
    }

  proc_foreach (p, proc_list)
    {
      xnd_assert (p->state == expected);
      /**
                 * If pre-checkpoint, it is necessary to include num_peers
                 * (number of processes in the checkpointed computation)
                 * and is_root_of_tree (root of process tree) information
                 * to inform each process.
                 */
      if (type == COORD_BARRIER_PRECKPT)
        {
          msg.num_peers = coord_info.num_peers;
          msg.is_root_of_tree = p->is_root_of_tree;
        }

      err = coord_send_msg (p->fd, &msg);
      if (err != 0)
        {
          xnd_error ("Failed to send %s to process %d\n",
                     xnd_msghdr_string (msg.hdr), p->real_pid);
          return -1;
        }
      p->state = next;
    }

  return 0;
}

int
coord_collective_prepare (enum coord_comm_type type)
{
  fd_set set;
  int ret, nfds, total;
  struct proc *p, *next;
  struct timeval tv = { 0, COORD_TIMEOUT_USEC };

  do
    {
      nfds = 0;
      total = 0;
      FD_ZERO (&set);
      proc_foreach_safe (p, next, proc_list)
        {
          if (proc_exited (p))
            {
              proc_list_remove (proc_list, p);
              continue;
            }
          total++;
          FD_SET (p->fd, &set);
          nfds = max (nfds, p->fd + 1);
        }

      if (total == 0)
        return 0;

      switch (type)
        {
        case COMM_BROADCAST:
          ret = select (nfds, NULL, &set, NULL, &tv);
          break;
        case COMM_REDUCE:
          ret = select (nfds, &set, NULL, NULL, &tv);
          break;
        default:
          unreachable ();
        }

      if (ret < 0)
        {
          xnd_error ("select: %s\n", strerror (errno));
          coord_exit (COORD_EXIT_FAILURE);
        }
    }
  while (ret != total);

  return total;
}

void
coord_wait_for_msg (void)
{
  fd_set set;
  int err, nfds;
  struct proc *p, *next;
  struct xnd_msg msg;
  struct timeval tv = { 0, COORD_TIMEOUT_USEC };

  nfds = 0;
  FD_ZERO (&set);
  proc_foreach (p, proc_list)
    {
      nfds = max (nfds, p->fd + 1);
      FD_SET (p->fd, &set);
      if (p->oob_fd != -1)
        {
          nfds = max (nfds, p->oob_fd + 1);
          FD_SET (p->oob_fd, &set);
        }
    }

  if ((err = select (nfds, &set, NULL, NULL, &tv)) <= 0)
    {
      if (err == -1)
        xnd_error ("select: %s\n", strerror (errno));
      return;
    }

  proc_foreach_safe (p, next, proc_list)
    {
      if (FD_ISSET (p->fd, &set))
        {
          err = coord_recv_msg (p->fd, &msg);
          if (err != 0)
            {
              proc_list_remove (proc_list, p);
              continue;
            }
          coord_handle_msg (p->fd, &msg);
        }
      if (p->oob_fd != -1 && FD_ISSET (p->oob_fd, &set))
        {
          err = coord_recv_msg (p->oob_fd, &msg);
          if (err != 0)
            {
              proc_list_remove (proc_list, p);
              continue;
            }
          coord_handle_msg (p->oob_fd, &msg);
        }
    }
}

void
coord_wait_for_connection (void)
{
  fd_set set;
  int fd, err, nfds;
  struct xnd_msg msg;
  struct proc *p;
  struct timeval tv = { 0, COORD_TIMEOUT_USEC };

  nfds = coord_info.listen_sock + 1;
  FD_ZERO (&set);
  FD_SET (coord_info.listen_sock, &set);

  if ((err = select (nfds, &set, NULL, NULL, &tv)) <= 0)
    {
      if (err == -1)
        xnd_perror ("select");
      return;
    }

  fd = accept (coord_info.listen_sock, NULL, NULL);
  if (fd < 0)
    {
      xnd_error ("accept: %s\n", strerror (errno));
      return;
    }

  xnd_assert (coord_recv_msg (fd, &msg) == 0);
  switch (msg.hdr)
    {
    case XND_CONNECT_LAUNCH:
      {
        coord_connect_with_process_on_launch (fd, &msg);
        break;
      }
    case XND_CONNECT_RESTART:
      {
        if (proc_list->size == 0)
          {
            coord_info.epoch = msg.epoch;
            coord_info.num_peers = msg.num_peers;
            coord_info.ckpt_interval = msg.ckpt_interval;
            uuid_copy (coord_info.xnd_uuid, msg.xnd_uuid);
          }
        coord_connect_with_process_on_restart (fd, &msg);
        break;
      }
    case XND_ATFORK_PREPARE:
      {
        coord_atfork (fd, &msg);
        break;
      }
    case XND_COMMAND:
      {
        coord_handle_command (fd, &msg);
        close (fd);
        break;
      }
    case XND_REAL_TO_VIRT:
      {
        p = proc_list_find_by_xnd_pid (proc_list, msg.xnd_pid);
        xnd_assert (p != NULL);
        p->oob_fd = fd;
        coord_send_real_to_virt (fd, &msg);
        break;
      }
    case XND_VIRT_TO_REAL:
      {
        p = proc_list_find_by_xnd_pid (proc_list, msg.xnd_pid);
        xnd_assert (p != NULL);
        p->oob_fd = fd;
        coord_send_virt_to_real (fd, &msg);
        break;
      }
    default:
      xnd_error ("Unexpected message: %s\n", xnd_msghdr_string (msg.hdr));
      coord_exit (COORD_EXIT_FAILURE);
    }
}

void
coord_connect_with_process_on_launch (int fd, struct xnd_msg *msg)
{
  struct proc *p, *parent;

  /**
         * If msg->real_pid already corresponds to a process in the process
         * list, then this process exec'd into a new process image and is
         * re-registering. Just allow it to re-register.
         */
  if (pid_table_real_pid_exists (msg->real_pid))
    {
      p = proc_list_find_by_real_pid (proc_list, msg->real_pid);
      close (p->fd);
      p->fd = fd;
      coord_send_handshake (p);
      return;
    }

  p = malloc (sizeof (struct proc));
  xnd_assert (p != NULL);

  p->fd = fd;
  p->oob_fd = -1;
  p->real_pid = msg->real_pid;
  p->real_ppid = msg->real_ppid;

  /* Should be initial startup (epoch == 0) */
  xnd_assert (coord_info.epoch == 0);

  if (pid_table_real_pid_exists (p->real_ppid))
    {
      parent = proc_list_find_by_real_pid (proc_list, p->real_ppid);
      xnd_assert (parent != NULL);
      p->virt_ppid = parent->virt_pid;
      p->xnd_ppid = parent->xnd_pid;
      p->xnd_pgid = parent->xnd_pgid;
      p->virt_pid = coord_next_virt_pid ();
      p->xnd_pid = coord_next_xnd_pid ();
    }
  else
    {
      p->virt_ppid = coord_next_virt_pid ();
      p->virt_pid = coord_next_virt_pid ();
      p->xnd_ppid = coord_next_xnd_pid ();
      p->xnd_pid = coord_next_xnd_pid ();
      p->xnd_pgid = p->xnd_pid;
    }

  coord_send_handshake (p);
  p->state = PROC_RUNNING;
  p->cleanup = proc_exit_callback;

  pid_table_update (p->virt_pid, p->real_pid);
  pid_table_update (p->virt_ppid, p->real_ppid);
  proc_list_add (proc_list, p);
}

void
coord_connect_with_process_on_restart (int fd, struct xnd_msg *msg)
{
  struct proc *p;

  p = malloc (sizeof (struct proc));
  xnd_assert (p != NULL);
  p->fd = fd;
  p->oob_fd = -1;

  p->real_pid = msg->real_pid;
  p->virt_pid = msg->virt_pid;
  p->real_ppid = msg->real_ppid;
  p->virt_ppid = msg->virt_ppid;

  p->xnd_pid = msg->xnd_pid;
  p->xnd_ppid = msg->xnd_ppid;
  p->xnd_pgid = msg->xnd_pgid;

  if (p->virt_pid >= coord_info.next_virt_pid)
    coord_info.next_virt_pid = p->virt_pid + 1;
  if (p->xnd_pid >= coord_info.next_xnd_pid)
    coord_info.next_xnd_pid = p->xnd_pid + 1;

  coord_send_handshake (p);
  p->state = PROC_RESTART_IN_PROGRESS;
  p->cleanup = proc_exit_callback;

  pid_table_update (p->virt_pid, p->real_pid);
  pid_table_update (p->virt_ppid, p->real_ppid);
  proc_list_add (proc_list, p);
}

void
coord_send_handshake (struct proc *p)
{
  struct xnd_msg msg;

  msg.hdr = XND_COORD_ACK;
  msg.ret = XND_SUCCESS;

  msg.real_pid = p->real_pid;
  msg.virt_pid = p->virt_pid;
  msg.real_ppid = p->real_ppid;
  msg.virt_ppid = p->virt_ppid;

  memcpy (msg.xnd_uuid, coord_info.xnd_uuid, sizeof (uuid_t));
  msg.xnd_pid = p->xnd_pid;
  msg.xnd_ppid = p->xnd_ppid;
  msg.xnd_pgid = p->xnd_pgid;

  if (coord_send_msg (p->fd, &msg) != 0)
    {
      xnd_error ("process %d failed to connect\n", p->real_pid);
      coord_exit (COORD_EXIT_FAILURE);
    }
}

void
coord_write_ckpt_manifest (void)
{
  u32 max_xnd_pid = 0, min_xnd_pid = UINT32_MAX;
  struct proc *p;
  int err;

  proc_foreach (p, proc_list)
    {
      max_xnd_pid = max (p->xnd_pid, max_xnd_pid);
      min_xnd_pid = min (p->xnd_pid, min_xnd_pid);
    }

  err = xnd_ckptfile_write_manifest (coord_info.num_peers, min_xnd_pid,
                                     max_xnd_pid, coord_info.xnd_uuid,
                                     coord_info.epoch);
  if (err != 0)
    {
      xnd_error ("Failed to write checkpoint manifest\n");
      coord_exit (COORD_EXIT_FAILURE);
    }
}

void
coord_determine_roots (void)
{
  struct proc *p, *parent;

  proc_foreach (p, proc_list)
    {
      parent = proc_list_find_by_real_pid (proc_list, p->real_ppid);
      if (parent)
        p->is_root_of_tree = false;
      else
        p->is_root_of_tree = true;
    }
}

static bool
coord_try_suspend (int *cnt)
{
  bool alive;
  int ret, total = 0, ready = 0;
  struct proc *p, *next;
  struct xnd_msg resp, msg = { .hdr = XND_CKPT_REQUEST };

  proc_foreach_safe (p, next, proc_list)
    {
      alive = true;
      switch (p->state)
        {
        case PROC_RUNNING:
          ret = coord_send_msg (p->fd, &msg);
          alive = (ret == 0);
          if (alive)
            p->state = PROC_RECV_CKPT_REQUEST;
          break;
        case PROC_RECV_CKPT_REQUEST:
          ret = coord_recv_msg (p->fd, &resp);
          alive = (ret == 0 && resp.hdr == XND_CKPT_READY);
          if (alive)
            p->state = PROC_READY_FOR_CKPT;
          break;
        case PROC_READY_FOR_CKPT:
          alive = (proc_exited (p) == false);
          if (alive)
            ready++;
          break;
        default:
          xnd_warn ("unexpected proc state: %d\n", p->state);
          break;
        }

      if (alive)
        total++;
      else
        proc_list_remove (proc_list, p);
    }

  *cnt = total;
  return (ready != total);
}

int
coord_suspend_processes (void)
{
  int cnt;
  bool retry;

  do
    {
      retry = coord_try_suspend (&cnt);
      if (retry)
        usleep (100);
    }
  while (retry);

  return cnt;
}

void
coord_wait_for_ckpt_completions (void)
{
  int err, total, expected = coord_info.num_peers;
  struct proc *p;
  struct xnd_msg msg;

  total = coord_collective_prepare (COMM_REDUCE);
  if (total != expected)
    {
      xnd_error ("Less checkpoint participants than expected\n"
                 "    Total checkpoint participants: %d\n"
                 " Expected checkpoint participants: %d\n",
                 total, expected);
      coord_exit (COORD_EXIT_FAILURE);
    }

  total = 0;
  proc_foreach (p, proc_list)
    {
      xnd_assert (p->state == PROC_CKPT_IN_PROGRESS);
      err = coord_recv_msg (p->fd, &msg);
      if (err == 0 && msg.hdr == XND_CKPT_DONE)
        {
          p->state = PROC_CKPT_COMPLETE;
          total++;
        }
    }

  if (total != expected)
    {
      xnd_error ("Less checkpoint completions than expected\n"
                 "    Total checkpoint completions: %d\n"
                 " Expected checkpoint completions: %d\n",
                 total, expected);
      coord_exit (COORD_EXIT_FAILURE);
    }
}

void
coord_do_checkpoint (void)
{
  int err, total;
  sigset_t set;
  bool success = true;
  u64 epoch = coord_info.epoch;

  TIMER_PUSH (Checkpoint);
  sigemptyset (&set);
  sigaddset (&set, SIGINT);
  sigaddset (&set, SIGQUIT);
  sigaddset (&set, SIGTERM);
  xpthread_sigmask (SIG_BLOCK, &set, NULL);

  /*
         * Wait until each process's checkpoint thread is ready to receive
         * the checkpoint request on the read end of the socket. Then,
         * broadcast XND_CKPT_REQUEST and receive XND_CKPT_READY individually
         * from each process.
         *
         * Now, each process will enter a barrier until the coordinator
         * allows them to complete their individual checkpoints (suspended)
         */
  total = coord_collective_prepare (COMM_BROADCAST);
  if (total == 0)
    goto sigmask_unblock;
  if (coord_suspend_processes () == 0)
    goto sigmask_unblock;

  /**
         * Now that each process is suspended, create the checkpoint
         * directory, determine which processes are roots of their process
         * trees, and determine the number of total peers in the computation.
         */
  err = xnd_ckptdir_create (coord_info.xnd_uuid, epoch);
  if (err != 0)
    {
      xnd_error ("Failed to create checkpoint directory\n");
      success = false;
      goto out;
    }

  coord_info.num_peers = proc_list->size;
  coord_determine_roots ();

  /**
         * Broadcast XND_CKPT_START to each process
         * (releasing pre-checkpoint barrier)
         */
  total = coord_collective_prepare (COMM_BROADCAST);
  xnd_assert (total == coord_info.num_peers);
  xnd_assert (coord_release_barrier (COORD_BARRIER_PRECKPT) == 0);

  /**
         * Wait for every process to finish their checkpoint (and send
         * XND_CKPT_DONE).
         */
  coord_wait_for_ckpt_completions ();
  coord_write_ckpt_manifest ();

  /**
         * All checkpoints are complete (each process is currently blocked
         * in another coordinator barrier).
         *
         * Now, broadcast XND_RESUME_AFTER_CKPT to allow each process
         * to continue.
         */
  xnd_assert (coord_release_barrier (COORD_BARRIER_POSTCKPT) == 0);

  /**
         * Remove previous checkpoint directory
         *  (consider making this configurable)
         */
  if (epoch != 0)
    xnd_ckptdir_unlink (coord_info.xnd_uuid, epoch - 1);

  coord_info.epoch++;
  TIMER_POP ();
out:
  if (success)
    {
      char base[XND_CKPTDIR_BASELEN];
      char sub[XND_CKPTDIR_SUBLEN];
      xnd_ckptdir_name (base, sub, coord_info.xnd_uuid, epoch);
      xnd_printf ("Checkpoint complete: %s/%s\n", base, sub);
    }
  else
    {
      xnd_error ("Checkpoint failed\n");
      /**
                 * Unlink contents and remove checkpoint directory
                 * if checkpoint files were not written successfully
                 */
      xnd_ckptdir_unlink (coord_info.xnd_uuid, epoch);
    }

sigmask_unblock:
  xpthread_sigmask (SIG_UNBLOCK, &set, NULL);
}

void
coord_send_virt_to_real (int fd, struct xnd_msg *msg)
{
  pid_t real, virt = msg->virt_pid;
  struct xnd_msg resp = { .hdr = XND_COORD_ACK, .ret = XND_SUCCESS };

  if ((real = pid_table_virtual_to_real (virt)) != -1)
    goto found;

  if ((real = proc_list_virt_to_real (proc_list, virt)) != -1)
    goto found;

  resp.ret = XND_FAILURE;
  resp.real_pid = -1;
  xnd_assert (coord_send_msg (fd, &resp) == 0);
  return;

found:
  resp.real_pid = real;
  xnd_assert (coord_send_msg (fd, &resp) == 0);
}

void
coord_send_real_to_virt (int fd, struct xnd_msg *msg)
{
  pid_t virt, real = msg->real_pid;
  struct xnd_msg resp = { .hdr = XND_COORD_ACK, .ret = XND_SUCCESS };

  if ((virt = pid_table_real_to_virtual (real)) != -1)
    goto found;

  if ((virt = proc_list_real_to_virt (proc_list, real)) != -1)
    goto found;

  resp.ret = XND_FAILURE;
  resp.virt_pid = -1;
  xnd_assert (coord_send_msg (fd, &resp) == 0);
  return;

found:
  resp.virt_pid = virt;
  xnd_assert (coord_send_msg (fd, &resp) == 0);
}

void
coord_do_restart (void)
{
  int total;
  uint64_t now, deadline;

  TIMER_PUSH (Restart);

  now = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);
  deadline = now + COORD_INIT_CONN_TIMEOUT;
  do
    {
      coord_wait_for_connection ();
      if (proc_list->size != 0)
        break;
      if ((kill (creator_pid (), 0) < 0 && errno == ESRCH)
          || (clock_gettime_nsec_np (CLOCK_UPTIME_RAW) >= deadline))
        {
          xnd_error ("Coordinator timeout waiting for first client\n");
          coord_exit (COORD_EXIT_FAILURE);
        }
    }
  while (proc_list->size == 0);

  while (proc_list->size < coord_info.num_peers)
    {
      coord_wait_for_connection ();
      if (proc_list->size == coord_info.num_peers)
        break;
      if (kill (creator_pid (), 0) < 0 && errno == ESRCH)
        {
          xnd_error ("Restart process exited early\n");
          coord_exit (COORD_EXIT_FAILURE);
        }
    }

  total = coord_collective_prepare (COMM_BROADCAST);
  if (total != coord_info.num_peers)
    {
      xnd_error ("Not all peers arrived in barrier\n");
      coord_exit (COORD_EXIT_FAILURE);
    }

  if (coord_release_barrier (COORD_BARRIER_POSTRESTART) != 0)
    {
      xnd_error ("Failed to release post-restart barrier\n");
      coord_exit (COORD_EXIT_FAILURE);
    }

  TIMER_POP ();
}

void
coord_atfork (int fd, struct xnd_msg *parent_msg)
{
  struct xnd_msg resp, child_msg;
  struct proc *child, *parent;
  int err;

  child = malloc (sizeof (struct proc));
  xnd_assert (child != NULL);

  /**
         * Reserve virtual pid and xnd_pid for child.
         * First, send child's virtual pid to parent.
         * Then, wait for the child to connect and initiate
         * handshake/registration with the child process.
         */
  child->fd = fd;
  child->oob_fd = -1;
  child->virt_pid = coord_next_virt_pid ();
  child->xnd_pid = coord_next_xnd_pid ();

  resp.hdr = XND_COORD_ACK;
  resp.ret = XND_SUCCESS;
  resp.virt_pid = child->virt_pid;

  err = coord_send_msg (fd, &resp);
  if (err != 0)
    {
      xnd_error ("Failed to send virtual pid to parent\n");
      coord_exit (COORD_EXIT_FAILURE);
    }

  /**
         * Parent (in coord_client_atfork_prepare) should have sent their
         * own virtual pid and xnd_pid (child's virt_ppid and xnd_ppid)
         */
  child->virt_ppid = parent_msg->virt_ppid;
  child->xnd_ppid = parent_msg->xnd_ppid;
  child->xnd_pgid = parent_msg->xnd_pgid;

  parent = proc_list_find_by_virt_pid (proc_list, child->virt_ppid);
  if (!parent)
    {
      xnd_error ("Parent not in process list (virtual pid: %d)\n",
                 child->virt_ppid);
      coord_exit (COORD_EXIT_FAILURE);
    }

  /* Wait for child to connect (and do handshake) */
  err = coord_recv_msg (fd, &child_msg);
  if (err != 0)
    {
      xnd_error ("Failed to receive child's message "
                 "(virtual pid: %d)\n",
                 child->virt_pid);
      coord_exit (COORD_EXIT_FAILURE);
    }

  xnd_assert (child_msg.hdr == XND_ATFORK_CHILD);
  child->real_pid = child_msg.real_pid;
  child->real_ppid = child_msg.real_ppid;
  xnd_assert (child->real_ppid == parent->real_pid);

  coord_send_handshake (child);

  child->state = PROC_RUNNING;
  child->cleanup = proc_exit_callback;
  pid_table_update (child->virt_pid, child->real_pid);
  pid_table_update (child->virt_ppid, child->real_ppid);
  proc_list_add (proc_list, child);
}

int
main (int argc, char *argv[])
{
  if (argc < 2)
    {
      xnd_error ("xnd_coordinator creator pid unspecified\n");
      exit (COORD_EXIT_FAILURE);
    }

  coord_info.creator_pid = atoi (argv[1]);
  coord_init ();

  /* Check for XND_COORD_RESTART_FLAG. */
  if (argc > 2 && strcmp (argv[2], XND_COORD_RESTART_FLAG) == 0)
    coord_do_restart ();

  coord_work ();
  coord_exit (COORD_EXIT_SUCCESS);
}
