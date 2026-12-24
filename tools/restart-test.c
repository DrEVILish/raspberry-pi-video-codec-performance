/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Plays a pipeline, stops it to READY and plays it again, N times: restart-test "PIPELINE" N. Fails on a hang or an error. */
#include <gst/gst.h>
#include <stdlib.h>

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  GstElement *p = argc == 3 ? gst_parse_launch (argv[1], NULL) : NULL;
  if (!p)
    return 2;
  GstBus *bus = gst_element_get_bus (p);
  for (int i = 0; i < atoi (argv[2]); i++) {
    gst_element_set_state (p, GST_STATE_PLAYING);
    GstMessage *m = gst_bus_timed_pop_filtered (bus, 10 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    if (!m || GST_MESSAGE_TYPE (m) == GST_MESSAGE_ERROR) {
      g_printerr ("round %d: %s\n", i, m ? "error" : "no end after 10 s");
      _Exit (1);
    }
    gst_message_unref (m);
    gst_element_set_state (p, GST_STATE_READY);
  }
  gst_element_set_state (p, GST_STATE_NULL);
  return 0;
}
