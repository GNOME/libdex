/* dex-disowned.c
 *
 * Copyright 2026 Christian Hergert <christian@sourceandstack.com>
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
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include "dex-disowned-private.h"
#include "dex-future-private.h"

struct _DexDisowned
{
  DexFuture       parent_instance;
  DexFuture      *future;
  DexScheduler   *scheduler;
  gpointer        data;
  GDestroyNotify  notify;
};

typedef struct _DexDisownedClass
{
  DexFutureClass parent_class;
} DexDisownedClass;

DEX_DEFINE_FINAL_TYPE (DexDisowned, dex_disowned, DEX_TYPE_FUTURE)

#undef DEX_TYPE_DISOWNED
#define DEX_TYPE_DISOWNED dex_disowned_type

static void
dex_disowned_finish (gpointer data)
{
  DexDisowned *self = data;

  dex_clear (&self->future);

  if (self->notify != NULL)
    {
      GDestroyNotify notify = g_steal_pointer (&self->notify);
      gpointer user_data = g_steal_pointer (&self->data);

      notify (user_data);
    }

  dex_clear (&self->scheduler);
  dex_unref (self);
}

static gboolean
dex_disowned_propagate (DexFuture *future,
                        DexFuture *completed)
{
  DexDisowned *self = (DexDisowned *)future;

  if (self->scheduler != NULL)
    dex_scheduler_push (self->scheduler, dex_disowned_finish, self);
  else
    dex_disowned_finish (self);

  return TRUE;
}

static void
dex_disowned_class_init (DexDisownedClass *klass)
{
  DEX_FUTURE_CLASS (klass)->propagate = dex_disowned_propagate;
}

static void
dex_disowned_init (DexDisowned *self)
{
}

void
dex_future_disown_direct (DexFuture      *future,
                          DexScheduler   *scheduler,
                          gpointer        data,
                          GDestroyNotify  notify)
{
  DexDisowned *self;

  g_return_if_fail (DEX_IS_FUTURE (future));
  g_return_if_fail (scheduler == NULL || DEX_IS_SCHEDULER (scheduler));

  self = (DexDisowned *)dex_object_create_instance (dex_disowned_type);
  self->future = future;
  if (scheduler != NULL && data != NULL && notify != NULL)
    self->scheduler = dex_ref (scheduler);
  self->data = data;
  self->notify = notify;

  dex_future_chain (future, DEX_FUTURE (self));
}
