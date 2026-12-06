/*
 * dex-future-weak-object.c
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
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <gio/gio.h>

#include "dex-error.h"
#include "dex-future-private.h"

typedef struct
{
  DexFuture parent_instance;
  GWeakRef weak_ref;
} DexFutureWeakObject;

typedef struct
{
  DexFutureClass parent_class;
} DexFutureWeakObjectClass;

static GType dex_future_weak_object_get_type (void);

DEX_DEFINE_FINAL_TYPE (DexFutureWeakObject, dex_future_weak_object, DEX_TYPE_FUTURE)

static void
dex_future_weak_object_observe (DexFuture *future)
{
  DexFutureWeakObject *self = (DexFutureWeakObject *)future;
  GObject *object;

  if ((object = g_weak_ref_get (&self->weak_ref)))
    {
      GValue value = G_VALUE_INIT;

      g_value_init (&value, G_OBJECT_TYPE (object));
      g_value_take_object (&value, object);
      dex_future_complete_steal (future, &value, NULL);
    }
  else
    {
      dex_future_complete (future,
                           NULL,
                           g_error_new_literal (DEX_ERROR,
                                                DEX_ERROR_OBJECT_DISPOSED,
                                                "Weakly referenced object no longer exists"));
    }
}

static void
dex_future_weak_object_finalize (DexObject *object)
{
  DexFutureWeakObject *self = (DexFutureWeakObject *)object;

  g_weak_ref_clear (&self->weak_ref);

  DEX_OBJECT_CLASS (dex_future_weak_object_parent_class)->finalize (object);
}

static void
dex_future_weak_object_class_init (DexFutureWeakObjectClass *klass)
{
  DexObjectClass *object_class = DEX_OBJECT_CLASS (klass);
  DexFutureClass *future_class = DEX_FUTURE_CLASS (klass);

  object_class->finalize = dex_future_weak_object_finalize;
  future_class->observe = dex_future_weak_object_observe;
}

static void
dex_future_weak_object_init (DexFutureWeakObject *self)
{
  g_weak_ref_init (&self->weak_ref, NULL);
}

/**
 * dex_future_new_for_weak_object: (constructor)
 * @value: (type GObject): the object to reference weakly
 *
 * Creates a future that resolves with @value when observed. Until then, the
 * future holds only a weak reference to @value. If @value has been finalized
 * before observation, the future rejects with %DEX_ERROR_OBJECT_DISPOSED.
 *
 * Once resolved, the future holds a strong reference to @value in its result.
 * This can be used as the second future of [ctor@Dex.Future.catch_future],
 * [ctor@Dex.Future.then_future], or [ctor@Dex.Future.finally_future].
 *
 * Returns: (transfer full): a future that promotes the weak reference when observed
 *
 * Since: 1.3
 */
DexFuture *
(dex_future_new_for_weak_object) (gpointer value)
{
  DexFutureWeakObject *self;

  dex_return_error_if_fail (G_IS_OBJECT (value));

  self = (DexFutureWeakObject *)dex_object_create_instance (dex_future_weak_object_get_type ());
  g_weak_ref_set (&self->weak_ref, value);

  return DEX_FUTURE (self);
}
