/* dex-future-select.c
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
#include "dex-future-set.h"

typedef struct
{
  DexFuture  parent_instance;
  DexFuture *awaiting;
  guint      position;
  guint      selecting : 1;
} DexFutureSelect;

typedef struct
{
  DexFutureClass parent_class;
} DexFutureSelectClass;

static GType dex_future_select_get_type (void);

DEX_DEFINE_FINAL_TYPE (DexFutureSelect, dex_future_select, DEX_TYPE_FUTURE)

static void
dex_future_select_discard (DexFuture *future)
{
  DexFutureSelect *self = (DexFutureSelect *)future;
  DexFuture *awaiting;

  dex_object_lock (self);
  awaiting = g_steal_pointer (&self->awaiting);
  dex_object_unlock (self);

  if (awaiting != NULL)
    {
      dex_future_discard (awaiting, future);
      dex_unref (awaiting);
    }
}

static void
dex_future_select_finalize (DexObject *object)
{
  dex_future_select_discard (DEX_FUTURE (object));

  DEX_OBJECT_CLASS (dex_future_select_parent_class)->finalize (object);
}

static gboolean
dex_future_select_propagate (DexFuture *future,
                             DexFuture *completed)
{
  DexFutureSelect *self = (DexFutureSelect *)future;
  DexFuture *awaiting;
  DexFuture *selected;
  gboolean selecting;
  gboolean abandoned;

  dex_object_lock (self);
  awaiting = g_steal_pointer (&self->awaiting);
  selecting = self->selecting;
  self->selecting = FALSE;
  abandoned = future->abandoned;
  dex_object_unlock (self);

  dex_clear (&awaiting);

  if (abandoned)
    return TRUE;

  if (!selecting || dex_future_is_rejected (completed))
    return FALSE;

  selected = dex_ref (dex_future_set_get_future_at (DEX_FUTURE_SET (completed), self->position));

  dex_object_lock (self);
  abandoned = future->abandoned;
  if (!abandoned)
    self->awaiting = dex_ref (selected);
  dex_object_unlock (self);

  if (!abandoned)
    {
      gboolean cancelled;

      dex_future_chain (selected, future);

      /* Check after chaining so the set cannot discard its last observer
       * between checking for abandonment and attaching this observer.
       */
      dex_object_lock (selected);
      cancelled = selected->abandoned && selected->status == DEX_FUTURE_STATUS_PENDING;
      dex_object_unlock (selected);

      if (cancelled)
        {
          dex_future_select_discard (future);
          dex_future_complete (future,
                               NULL,
                               g_error_new_literal (G_IO_ERROR,
                                                    G_IO_ERROR_CANCELLED,
                                                    "Selected future was discarded"));
        }

      dex_object_lock (self);
      abandoned = future->abandoned;
      dex_object_unlock (self);

      if (abandoned)
        dex_future_discard (selected, future);
    }

  dex_unref (selected);

  return TRUE;
}

static void
dex_future_select_class_init (DexFutureSelectClass *klass)
{
  DexObjectClass *object_class = DEX_OBJECT_CLASS (klass);
  DexFutureClass *future_class = DEX_FUTURE_CLASS (klass);

  object_class->finalize = dex_future_select_finalize;

  future_class->propagate = dex_future_select_propagate;
  future_class->discard = dex_future_select_discard;
}

static void
dex_future_select_init (DexFutureSelect *self)
{
}

/**
 * dex_future_select: (constructor)
 * @future: (transfer full): a [class@Dex.FutureSet]
 * @position: the zero-based position of the future to select
 *
 * Creates a future which waits for @future to resolve, then resolves or
 * rejects with the result of the future at @position within the set.
 * Positions follow the order used to construct the set, regardless of the
 * order in which its futures complete.
 *
 * If the set rejects, its error is propagated without selecting a future.
 * If the selected future is still pending when the set resolves, the result
 * waits for that future to complete. If the selected future was already
 * discarded and is still pending when observed, the result rejects with
 * %G_IO_ERROR_CANCELLED.
 *
 * For example, `dex_future_select (dex_future_all (first, second, third, NULL), 2)`
 * waits for the set to resolve and then returns the result of `third`.
 *
 * This function does not require a scheduler on the calling thread.
 *
 * It is a programmer error to pass a future which is not a future set or
 * to select a position outside the set.
 *
 * Returns: (transfer full): a future for the selected result
 *
 * Since: 1.3
 */
DexFuture *
(dex_future_select) (DexFuture *future,
                     guint      position)
{
  DexFutureSelect *self;

  dex_return_error_if_fail (DEX_IS_FUTURE_SET (future));
  dex_return_error_if_fail (position < dex_future_set_get_size (DEX_FUTURE_SET (future)));

  self = (DexFutureSelect *)dex_object_create_instance (dex_future_select_get_type ());
  self->awaiting = future;
  self->position = position;
  self->selecting = TRUE;

  dex_future_chain (future, DEX_FUTURE (self));

  return DEX_FUTURE (self);
}
