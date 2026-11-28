/* dex-gate.c
 *
 * Copyright 2026 Christian Hergert <christian@sourceandstack.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <gio/gio.h>

#include "dex-future-private.h"
#include "dex-thread-storage-private.h"

typedef enum
{
  DEX_GATE_THEN,
  DEX_GATE_CATCH,
  DEX_GATE_FINALLY,
} DexGateKind;

typedef enum
{
  DEX_GATE_INACTIVE,
  DEX_GATE_PREREQUISITE,
  DEX_GATE_NEXT,
  DEX_GATE_DONE,
} DexGatePhase;

typedef struct
{
  DexFuture     parent_instance;
  DexFuture    *awaiting;
  DexFuture    *next;
  DexGateKind   kind;
  DexGatePhase  phase;
  GList         work_link;
  DexFuture    *work_dependency;
  gboolean      work_attach;
  GList         cleanup_link;
  gboolean      cleanup_discard;
  gboolean      cleanup_finalizing;
} DexGate;

typedef struct
{
  DexFutureClass parent_class;
} DexGateClass;

static GType dex_gate_get_type (void);
static void  dex_gate_queue    (GList *link);

DEX_DEFINE_FINAL_TYPE (DexGate, dex_gate, DEX_TYPE_FUTURE)

static void
dex_gate_discard (DexFuture *future)
{
  DexGate *self = (DexGate *)future;

  dex_object_lock (self);
  if (self->phase == DEX_GATE_DONE)
    {
      dex_object_unlock (self);
      return;
    }

  self->cleanup_discard = self->phase != DEX_GATE_INACTIVE;
  self->phase = DEX_GATE_DONE;
  dex_object_unlock (self);

  dex_ref (self);

  dex_future_complete (future,
                       NULL,
                       g_error_new_literal (G_IO_ERROR,
                                            G_IO_ERROR_CANCELLED,
                                            "Future continuation was discarded"));

  dex_gate_queue (&self->cleanup_link);
}

static void
dex_gate_cleanup (DexGate *self)
{
  DexFuture *awaiting = g_steal_pointer (&self->awaiting);
  DexFuture *next = g_steal_pointer (&self->next);
  gboolean finalizing = self->cleanup_finalizing;

  if (awaiting != NULL && self->cleanup_discard)
    dex_future_discard (awaiting, DEX_FUTURE (self));

  dex_clear (&awaiting);
  dex_clear (&next);

  if (finalizing)
    DEX_OBJECT_CLASS (dex_gate_parent_class)->finalize (DEX_OBJECT (self));
  else
    dex_unref (self);
}

static void
dex_gate_attach (DexGate   *self,
                 DexFuture *dependency)
{
  DexFuture *future = DEX_FUTURE (self);
  gboolean cancelled;
  gboolean abandoned;

  dex_object_lock (dependency);
  cancelled = dependency->abandoned && dependency->status == DEX_FUTURE_STATUS_PENDING;
  dex_object_unlock (dependency);

  if (cancelled)
    {
      dex_future_abandon (future);
      return;
    }

  dex_future_chain (dependency, future);

  dex_object_lock (dependency);
  cancelled = dependency->abandoned && dependency->status == DEX_FUTURE_STATUS_PENDING;
  dex_object_unlock (dependency);

  if (cancelled)
    dex_future_abandon (future);

  dex_object_lock (self);
  abandoned = future->abandoned;
  dex_object_unlock (self);

  if (abandoned)
    dex_future_discard (dependency, future);
}

static void
dex_gate_queue (GList *link)
{
  DexThreadStorage *storage = dex_thread_storage_get ();
  GQueue local_queue = G_QUEUE_INIT;

  g_assert (link != NULL);
  g_assert (link->prev == NULL);
  g_assert (link->next == NULL);

  if (storage->gate_queue != NULL)
    {
      g_queue_push_tail_link (storage->gate_queue, link);
      return;
    }

  storage->gate_queue = &local_queue;
  g_queue_push_tail_link (&local_queue, link);

  while ((link = g_queue_pop_head_link (&local_queue)))
    {
      DexGate *gate = link->data;

      if (link == &gate->cleanup_link)
        {
          dex_gate_cleanup (gate);
        }
      else
        {
          DexFuture *work_dependency = g_steal_pointer (&gate->work_dependency);
          gboolean work_attach = gate->work_attach;

          if (work_attach)
            dex_gate_attach (gate, work_dependency);
          else
            dex_future_complete_from (DEX_FUTURE (gate), work_dependency);

          dex_unref (work_dependency);
          dex_unref (gate);
        }
    }

  storage->gate_queue = NULL;
}

static void
dex_gate_dispatch (DexGate   *self,
                   DexFuture *dependency,
                   gboolean   attach)
{
  g_assert (self != NULL);
  g_assert (DEX_IS_FUTURE (dependency));
  g_assert (self->work_dependency == NULL);

  dex_ref (self);
  self->work_dependency = dependency;
  self->work_attach = attach;

  dex_gate_queue (&self->work_link);
}

static void
dex_gate_observe (DexFuture *future)
{
  DexGate *self = (DexGate *)future;
  DexFuture *dependency = NULL;

  dex_object_lock (self);
  if (self->phase == DEX_GATE_INACTIVE && !future->abandoned)
    {
      self->phase = DEX_GATE_PREREQUISITE;
      dependency = dex_ref (self->awaiting);
    }
  dex_object_unlock (self);

  if (dependency != NULL)
    dex_gate_dispatch (self, dependency, TRUE);
}

static gboolean
dex_gate_propagate (DexFuture *future,
                    DexFuture *completed)
{
  DexGate *self = (DexGate *)future;
  DexFuture *awaiting;
  DexFuture *next = NULL;
  DexFuture *unused = NULL;
  gboolean resolved = dex_future_is_resolved (completed);

  dex_object_lock (self);

  if (future->abandoned ||
      self->phase == DEX_GATE_DONE ||
      self->awaiting != completed)
    {
      dex_object_unlock (self);
      return TRUE;
    }

  awaiting = g_steal_pointer (&self->awaiting);

  if (self->phase == DEX_GATE_PREREQUISITE &&
      (self->kind == DEX_GATE_FINALLY ||
       (self->kind == DEX_GATE_THEN && resolved) ||
       (self->kind == DEX_GATE_CATCH && !resolved)))
    {
      self->phase = DEX_GATE_NEXT;
      self->awaiting = g_steal_pointer (&self->next);
      next = dex_ref (self->awaiting);
    }
  else
    {
      self->phase = DEX_GATE_DONE;
      unused = g_steal_pointer (&self->next);
    }

  dex_object_unlock (self);

  dex_clear (&awaiting);
  dex_clear (&unused);

  if (next != NULL)
    dex_gate_dispatch (self, next, TRUE);
  else
    dex_gate_dispatch (self, dex_ref (completed), FALSE);

  return TRUE;
}

static void
dex_gate_finalize (DexObject *object)
{
  DexGate *self = (DexGate *)object;

  g_assert (self->work_dependency == NULL);
  g_assert (self->work_link.prev == NULL);
  g_assert (self->work_link.next == NULL);

  self->cleanup_discard = self->phase != DEX_GATE_INACTIVE;
  self->cleanup_finalizing = TRUE;

  dex_gate_queue (&self->cleanup_link);
}

static void
dex_gate_class_init (DexGateClass *klass)
{
  DexObjectClass *object_class = DEX_OBJECT_CLASS (klass);
  DexFutureClass *future_class = DEX_FUTURE_CLASS (klass);

  object_class->finalize = dex_gate_finalize;

  future_class->observe = dex_gate_observe;
  future_class->propagate = dex_gate_propagate;
  future_class->discard = dex_gate_discard;
}

static void
dex_gate_init (DexGate *self)
{
  self->work_link.data = self;
  self->cleanup_link.data = self;
}

static DexFuture *
dex_gate_new (DexFuture   *prerequisite,
              DexFuture   *next,
              DexGateKind  kind)
{
  DexGate *self;

  g_assert (DEX_IS_FUTURE (prerequisite));
  g_assert (DEX_IS_FUTURE (next));

  self = (DexGate *)dex_object_create_instance (dex_gate_get_type ());
  self->awaiting = prerequisite;
  self->next = next;
  self->kind = kind;

  return DEX_FUTURE (self);
}

/**
 * dex_future_then_future: (constructor)
 * @prerequisite: (transfer full): the future to wait for first
 * @next: (transfer full): the future to observe after @prerequisite resolves
 *
 * Creates a lazy continuation which observes @next when @prerequisite resolves.
 *
 * Observing the continuation activates @prerequisite. On success, it observes
 * @next and adopts its result. Otherwise it propagates @prerequisite's error.
 *
 * Neither input is observed at construction until its result is observed.
 * Use [class@Dex.Deferred] for @next to defer work after @prerequisite completes.
 *
 * Discarding rejects with %G_IO_ERROR_CANCELLED, discards the active observation,
 * and releases unobserved inputs.
 *
 * Returns: (transfer full): a lazy continuation
 *
 * Since: 1.3
 */
DexFuture *
(dex_future_then_future) (DexFuture *prerequisite,
                          DexFuture *next)
{
  dex_return_error_if_fail (DEX_IS_FUTURE (prerequisite));
  dex_return_error_if_fail (DEX_IS_FUTURE (next));

  return dex_gate_new (prerequisite, next, DEX_GATE_THEN);
}

/**
 * dex_future_catch_future: (constructor)
 * @prerequisite: (transfer full): the future to wait for first
 * @next: (transfer full): the future to observe after @prerequisite rejects
 *
 * Creates a lazy continuation which observes @next when @prerequisite rejects.
 *
 * The continuation adopts @next's result on rejection, otherwise it preserves
 * @prerequisite's value. Activation and cancellation follow
 * [ctor@Dex.Future.then_future].
 *
 * Returns: (transfer full): a lazy continuation
 *
 * Since: 1.3
 */
DexFuture *
(dex_future_catch_future) (DexFuture *prerequisite,
                           DexFuture *next)
{
  dex_return_error_if_fail (DEX_IS_FUTURE (prerequisite));
  dex_return_error_if_fail (DEX_IS_FUTURE (next));

  return dex_gate_new (prerequisite, next, DEX_GATE_CATCH);
}

/**
 * dex_future_finally_future: (constructor)
 * @prerequisite: (transfer full): the future to wait for first
 * @next: (transfer full): the future to observe after @prerequisite resolves or rejects
 *
 * Creates a lazy continuation which observes @next when @prerequisite resolves or rejects.
 *
 * The continuation adopts @next's result. Activation and cancellation follow
 * [ctor@Dex.Future.then_future].
 *
 * Returns: (transfer full): a lazy continuation
 *
 * Since: 1.3
 */
DexFuture *
(dex_future_finally_future) (DexFuture *prerequisite,
                             DexFuture *next)
{
  dex_return_error_if_fail (DEX_IS_FUTURE (prerequisite));
  dex_return_error_if_fail (DEX_IS_FUTURE (next));

  return dex_gate_new (prerequisite, next, DEX_GATE_FINALLY);
}
