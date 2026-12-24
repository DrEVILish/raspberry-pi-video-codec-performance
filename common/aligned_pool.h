/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Output pictures on cache-line boundaries. GStreamer's default is 16 bytes, and into such a buffer a Pi 4 reads every
 * line of the picture from memory before writing it (17 MB per 4K YUY2 frame: 15% of the CineForm decoder's speed). */
#pragma once
#include <gst/video/video.h>

/* For a pool's config, before gst_buffer_pool_set_config. */
static inline void
cutepi_align_config (GstStructure * cfg)
{
  GstAllocator *a = NULL;
  GstAllocationParams p;
  gst_allocation_params_init (&p);
  gst_buffer_pool_config_get_allocator (cfg, &a, &p);
  p.align |= 63;
  gst_buffer_pool_config_set_allocator (cfg, a, &p);
}

/* For decide_allocation, before calling the parent class. */
static inline void
cutepi_align_query (GstQuery * q)
{
  GstAllocator *a = NULL;
  GstAllocationParams p;
  gst_allocation_params_init (&p);
  gboolean have = gst_query_get_n_allocation_params (q) > 0;
  if (have)
    gst_query_parse_nth_allocation_param (q, 0, &a, &p);
  p.align |= 63;
  if (have)
    gst_query_set_nth_allocation_param (q, 0, a, &p);
  else
    gst_query_add_allocation_param (q, a, &p);
  gst_clear_object (&a);
}

/* For decide_allocation, before calling the parent class, in a decoder that holds `held` pictures at once: a downstream
 * pool that never gives out that many would block it for ever, so it gets one of its own. */
static inline void
cutepi_pool_query (GstQuery * q, guint held)
{
  if (!gst_query_get_n_allocation_pools (q))
    return;
  GstBufferPool *pool;
  guint size, min, max;
  gst_query_parse_nth_allocation_pool (q, 0, &pool, &size, &min, &max);
  const gboolean small = max && max < held;
  gst_query_set_nth_allocation_pool (q, 0, small ? NULL : pool, size, MAX (min, held), small ? 0 : max);
  gst_clear_object (&pool);
}
