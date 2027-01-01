/* xnd_restart.cpp */
#include "xnd_restart.h"
#include "ckptfile.h"
#include "util/env.h"
#include "util/path.h"
#include "platform/exe.h"
#include "coordinator/xnd_coord_api.h"

#include <mach/mach.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <spawn.h>
#include <errno.h>
#include <unordered_map>
#include <algorithm>
#include <vector>
#include <string>

using namespace xnd;

static void usage (const char *);

extern char **environ;

static std::vector<xnd_restart_target *> targets;
static std::vector<xnd_restart_target *> independent_roots;

static bool restart_pause = false;
static xnd_restart_dag *dag = nullptr;
static xnd_restart_info *info = nullptr;

[[noreturn]]
void
xnd_restart_target::exec_restart(void) const noexcept
{
  int err;
  short flags;
  posix_spawnattr_t attr;
  char *const argv[5] =
    {
      info->restart, const_cast <char *> ("-c"), this->path_to_ckpt (),
      restart_pause ? const_cast <char *> ("-p") : nullptr, nullptr,
    };

  posix_spawnattr_init (&attr);
  flags = POSIX_SPAWN_SETEXEC | POSIX_SPAWN_DISABLE_ASLR;

  if ((err = posix_spawnattr_setflags (&attr, flags)) != 0)
    {
      xnd_error ("posix_spawnattr_setflags: %s\n", strerror (err));
      exit (XND_EXIT_FAILURE);
    }

  /* keep libmalloc's vm_reclaim region out of the restore range */
  env_set_malloc_large_cache_disabled ();

  err = posix_spawn (nullptr, argv[0], nullptr, &attr, argv, environ);
  if (err != 0)
    {
      xnd_error ("posix_spawn: %s\n", strerror (err));
      posix_spawnattr_destroy (&attr);
      exit (XND_EXIT_FAILURE);
    }

  unreachable ();
}

void
xnd_restart_target::create_child (void) const noexcept
{
  switch (fork ())
    {
    case -1:
      xnd_error ("fork: %s\n", strerror (errno));
      exit (XND_EXIT_FAILURE);
    case 0:
      this->create_process (false);
      unreachable ();
    default:
      return;
  }
}

void
xnd_restart_target::create_orphan (bool create_roots) const noexcept
{
  pid_t child;

  child = fork ();
  switch (child)
    {
    case -1:
      xnd_error ("fork: %s\n", strerror (errno));
      exit(XND_EXIT_FAILURE);
    case 0:
      switch (fork ())
        {
        case -1:
          xnd_error ("fork: %s\n", strerror (errno));
          exit (XND_EXIT_FAILURE);
        case 0:
          this->create_process (create_roots);
          unreachable ();
        default:
          exit (0);
        }
    default:
      xnd_assert (waitpid (child, nullptr, 0) == child);
      return;
    }
}

void
xnd_restart_target::create_process (bool create_roots) const noexcept
{
  auto self = const_cast<xnd_restart_target *> (this);

  if (create_roots)
    for (auto ir : independent_roots)
      if (ir != self)
        ir->create_orphan (false);

  for (auto child : dag->children_of (self))
    {
      xnd_assert (child != self);
      if (self->was_session_leader_of (child))
        continue;
      else if (self->was_group_leader_of (child))
        continue;
      child->create_child ();
    }

  if (self->was_session_leader ())
    {
      if (getpid () != getsid (0))
        {
          xnd_assert (getpid () != getpgrp ());
          if (setsid () == -1)
            xnd_error ("setsid: %s\n", strerror (errno));
        }
    }
  else if (self->was_group_leader ())
    {
      if (getpid () != getpgrp ())
        if (setpgid (0, 0) == -1)
          xnd_error ("setpgid: %s\n", strerror (errno));
    }

  for (auto t : targets)
    {
      if (t == self)
        continue;
      if (self->was_session_leader_of (t))
        {
          if (self->was_parent_of (t))
            t->create_child ();
          else if (t->was_root_of_tree ())
            t->create_orphan (false);
        }
      else if (self->was_group_leader_of (t))
        {
          if (self->was_parent_of (t))
            t->create_child ();
          else if (t->was_root_of_tree ())
            t->create_orphan (false);
        }
    }

  self->exec_restart();
}

void
xnd_restart_info::process_targets (void) const noexcept
{
  targets.reserve (this->manifest.entry_count);
  for (auto i = 0u; i < this->manifest.entry_count; i++)
    {
      auto xnd_pid = this->manifest.xnd_pids[i];
      auto t = new xnd_restart_target (this->ckpt_dir, xnd_pid);

      xnd_assert (t->num_peers () == this->manifest.entry_count);
      targets.push_back (t);
    }

  dag = new xnd_restart_dag (targets);
  std::ranges::for_each (targets, [&] (auto t) {
    if (dag->indegree_of (t))
      {
        xnd_assert (t->was_root_of_tree () == false);
        return;
      }
    xnd_assert (t->was_root_of_tree ());
    auto it = std::ranges::find_if (targets, [&] (auto s) {
      return s != t && s->was_session_leader_of (t);
    });
    if (it == targets.end ())
      independent_roots.push_back (t);
  });

  xnd_assert(independent_roots.size () != 0);
  auto it = std::ranges::find_if (independent_roots, [&](auto ir) {
    return ir->was_not_orphan ();
  });

  if (it != independent_roots.end ())
    {
      static_cast<xnd_restart_target *> (*it)->create_process (true);
      unreachable (); /* create_process never returns */
    }
  else
    independent_roots[0]->create_orphan (true);
}

static void
usage (const char *path)
{
  const char *fmt =
    "Usage: %s [-hp] directory\n";
  fprintf (stderr, fmt, path);
}

int
main (int argc, char *argv[])
{
  int c;
  const char *ckpt_dir = nullptr;
  struct xnd_manifest mf;

  while ((c = getopt (argc, argv, "hp")) != -1)
    switch (c)
      {
      case 'h':
        usage (argv[0]);
        exit (XND_EXIT_SUCCESS);
      case 'p':
        restart_pause = true;
        break;
      case '?':
      default:
        usage (argv[0]);
        exit (XND_EXIT_FAILURE);
      }

  if ((argc - optind) <= 0)
    {
      usage (argv[0]);
      exit (XND_EXIT_FAILURE);
    }

  ckpt_dir = argv[optind];
  if (xnd_ckptdir_read_manifest (ckpt_dir, &mf) < 0)
    {
      xnd_error ("Invalid checkpoint directory: %s\n", ckpt_dir);
      exit (XND_EXIT_FAILURE);
    }

  /* Launch the coordinator. */
  if (spawn_coord_at_restart () < 0)
    {
      xnd_error ("Failed to spawn coordinator\n");
      exit (XND_EXIT_FAILURE);
    }

  /* Set DYLD_SHARED_REGION=private; Each restart target inherits the
     environment variable and has a private shared cache. */
  env_set_dyld_shared_region_private ();

  info = new xnd_restart_info (ckpt_dir, &mf);
  info->process_targets ();

  exit (0);
}
