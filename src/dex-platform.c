/* dex-platform.c
 *
 * Copyright 2022 Christian Hergert <christian@sourceandstack.com>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as
 * published by the Free Software Foundation; either version 2.1 of the
 * License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef __linux__
# ifndef _GNU_SOURCE
#  define _GNU_SOURCE
# endif
#endif

#include "config.h"

#include "dex-platform.h"

#ifdef __linux__
# include <errno.h>
# include <sched.h>
#endif

#ifdef G_OS_WIN32
# include <windows.h>
#else
# include <unistd.h>
#endif

gsize
dex_get_page_size (void)
{
  static gsize page_size;

  if G_UNLIKELY (page_size == 0)
    {
#ifdef G_OS_WIN32
      SYSTEM_INFO si;
      GetSystemInfo (&si);
      page_size = si.dwPageSize;
#else
      page_size = sysconf (_SC_PAGESIZE);
#endif
    }

  return page_size;
}

gsize
dex_get_min_stack_size (void)
{
  static gsize min_stack_size;

  if G_UNLIKELY (min_stack_size == 0)
    {
#ifdef G_OS_WIN32
      /* Probably need to base this on granularity or something,
       * because the default stack size of 1MB is likely too much.
       */
      min_stack_size = 4096*16;
#else
      long sc_thread_stack_min;

      /* On FreeBSD we can get 2048 for min-stack-size which
       * doesn't really work well for pretty much anything.
       * Even when we round up to 4096 we trivially hit the
       * guard page. Perhaps something still needs to be
       * fixed in DexStack to ensure we don't write somewhere
       * we shouldn't, but the easiest thing to do right now
       * is to just enforce 2+pages + guard page.
       */
      min_stack_size = dex_get_page_size () * 2;

      sc_thread_stack_min = sysconf (_SC_THREAD_STACK_MIN);
      if (sc_thread_stack_min != -1 && sc_thread_stack_min > min_stack_size)
        min_stack_size = sc_thread_stack_min;
#endif
    }

  return min_stack_size;
}

#ifdef __linux__
static char *
dex_get_core_siblings (guint cpu)
{
  char *path;
  char *contents = NULL;

  path = g_strdup_printf ("/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", cpu);

  if (!g_file_get_contents (path, &contents, NULL, NULL))
    {
      g_free (path);
      g_free (contents);
      return NULL;
    }

  g_free (path);
  g_strstrip (contents);

  if (*contents == '\0')
    g_clear_pointer (&contents, g_free);

  return contents;
}

static guint
dex_get_available_parallelism_linux (void)
{
  GHashTable *cores = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  cpu_set_t *mask = NULL;
  gsize mask_size = sizeof (cpu_set_t);
  guint n_cpus = 0;
  guint parallelism = 0;
  gboolean have_topology = TRUE;

  for (;;)
    {
      g_free (mask);
      mask = g_malloc0 (mask_size);

      if (sched_getaffinity (0, mask_size, mask) == 0)
        break;

      if (errno != EINVAL || mask_size >= 1024 * 1024)
        goto out;

      mask_size *= 2;
    }

  for (guint cpu = 0; cpu < mask_size * 8; cpu++)
    {
      if (!CPU_ISSET_S (cpu, mask_size, mask))
        continue;

      n_cpus++;

      if (have_topology)
        {
          char *siblings;

          if ((siblings = dex_get_core_siblings (cpu)))
            g_hash_table_add (cores, siblings);
          else
            have_topology = FALSE;
        }
    }

  parallelism = have_topology ? g_hash_table_size (cores) : n_cpus;

out:
  g_free (mask);
  g_hash_table_unref (cores);

  return parallelism;
}
#endif

/**
 * dex_get_available_parallelism:
 *
 * Estimates how many CPU-intensive tasks can usefully run in parallel.
 *
 * On Linux, this counts distinct physical cores represented in the calling
 * thread's CPU affinity mask. Hardware threads sharing a core count as one,
 * even when only some of that core's hardware threads are allowed. If CPU
 * topology is unavailable, it counts logical CPUs in the affinity mask.
 * On other platforms, or if affinity cannot be queried, it falls back to
 * [func@GLib.get_num_processors]. The result is always at least one.
 *
 * The result includes capacity for the calling thread. It neither reserves
 * a core for the main thread nor imposes a thread pool size limit. CPU quotas
 * and competing workloads are not accounted for, so this is a sizing hint,
 * not a guarantee of CPU availability or optimal performance.
 *
 * This function does not create threads or require [func@Dex.init]. It queries
 * the calling thread's current affinity on each call and may read CPU topology
 * files. Use it when configuring parallel work rather than in a hot path.
 *
 * Returns: an estimate of available parallelism, at least one
 *
 * Since: 1.3
 */
guint
dex_get_available_parallelism (void)
{
#ifdef __linux__
  guint parallelism = dex_get_available_parallelism_linux ();

  if (parallelism > 0)
    return parallelism;
#endif

  return MAX (1, g_get_num_processors ());
}
