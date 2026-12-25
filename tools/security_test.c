// SPDX-License-Identifier: LGPL-2.1-or-later
// All USB access and time are simulated; no device or biometric data is used.
#include <drivers_api.h>
#include <stdio.h>
#include <string.h>
static GCancellable *cancel;
static GError *open_error;
static gboolean open_done;
static guint packets, mode, reset_calls, claim_calls, release_calls;
static FpDevice *device;
static gint64 clock_us;
static GUsbDevice *mock_get(FpDevice *d) { return NULL; }
static GCancellable *mock_cancel(FpDevice *d) { return cancel; }
static gboolean mock_reset(GUsbDevice *d, GError **e) {
  reset_calls++;
  if (mode == 6) { g_set_error_literal(e, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_IO, "reset failed"); return FALSE; }
  return TRUE;
}
static GPtrArray *mock_interfaces(GUsbDevice *d, GError **e) { return NULL; }
static gboolean mock_claim(GUsbDevice *d, gint i, GUsbDeviceClaimInterfaceFlags f, GError **e) {
  claim_calls++;
  if (mode == 5) { g_set_error_literal(e, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_BUSY, "already claimed"); return FALSE; }
  return TRUE;
}
static gboolean mock_release(GUsbDevice *d, gint i, GUsbDeviceClaimInterfaceFlags f, GError **e) { release_calls++; return TRUE; }
static void mock_complete(FpDevice *d, GError *e) { open_error = e; open_done = TRUE; }
static gint64 mock_clock(void) { return clock_us; }
static gboolean mock_bulk(GUsbDevice *d, guint8 ep, guint8 *buf, gsize len, gsize *n, guint t, GCancellable *c, GError **e) {
  if (c && g_cancellable_set_error_if_cancelled(c, e)) return FALSE;
  packets++;
  if (mode == 1 || (mode == 2 && packets > 2)) {
    g_set_error_literal(e, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT, "quiet endpoint"); return FALSE;
  }
  if (mode == 3) { g_set_error_literal(e, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE, "unplugged"); return FALSE; }
  if (mode == 4) clock_us += 100000;
  *n = len; memset(buf, 0x42, len); return TRUE;
}
static void mock_bulk_async(GUsbDevice *d, guint8 ep, guint8 *buf, gsize len,
                            guint t, GCancellable *c, GAsyncReadyCallback cb, gpointer data) {
  GTask *task = g_task_new(NULL, NULL, cb, data);
  GError *err = NULL;
  gsize n = 0;
  if (mock_bulk(d, ep, buf, len, &n, t, c, &err))
    g_task_return_int(task, (gssize)n);
  else
    g_task_return_error(task, err);
  g_object_unref(task);
}
static gssize mock_bulk_finish(GUsbDevice *d, GAsyncResult *res, GError **e) {
  return g_task_propagate_int(G_TASK(res), e);
}
#define fpi_device_get_usb_device mock_get
#define fpi_device_get_cancellable mock_cancel
#define g_usb_device_get_interfaces mock_interfaces
#define g_usb_device_reset mock_reset
#define g_usb_device_claim_interface mock_claim
#define g_usb_device_release_interface mock_release
#define fpi_device_open_complete mock_complete
#define g_usb_device_bulk_transfer mock_bulk
#define g_usb_device_bulk_transfer_async mock_bulk_async
#define g_usb_device_bulk_transfer_finish mock_bulk_finish
#define g_get_monotonic_time mock_clock
#include "../src/focaltech_c652.c"

static void run_open(void) {
  open_done = FALSE;
  dev_open(device);
  while (!open_done)
    g_main_context_iteration(NULL, TRUE);
}

static void reset_counters(void) {
  packets = 0; clock_us = 0;
  reset_calls = claim_calls = release_calls = 0;
}
static void assert_open_failed_cleanup(void) {
  g_assert_cmpuint(reset_calls, ==, 1);
  g_assert_cmpuint(claim_calls, ==, 1);
  g_assert_cmpuint(release_calls, ==, 1);
}
static void continuous(void) {
  if (g_test_subprocess()) {
    mode = 0; reset_counters();
    run_open();
    g_assert_nonnull(open_error);
    g_assert_cmpuint(packets, <, 1024);
    assert_open_failed_cleanup();
    g_clear_error(&open_error);
    return;
  }
  g_test_trap_subprocess(NULL, 500000, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed();
}
static void quiet(void) {
  for (mode = 1; mode <= 2; mode++) {
    reset_counters(); run_open();
    g_assert_no_error(open_error);
    g_assert_cmpuint(packets, <=, 3);
    g_assert_cmpuint(packets, >, 0);
    g_assert_cmpuint(reset_calls, ==, 1);
    g_assert_cmpuint(claim_calls, ==, 1);
    g_assert_cmpuint(release_calls, ==, 0);
  }
}
static void unplug(void) {
  mode = 3; reset_counters(); run_open();
  g_assert_error(open_error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE);
  assert_open_failed_cleanup();
  g_clear_error(&open_error);
}
static void deadline(void) {
  mode = 4; reset_counters(); run_open();
  g_assert_nonnull(open_error);
  g_assert_cmpuint(packets, <=, 3);
  assert_open_failed_cleanup();
  g_clear_error(&open_error);
}
static void cancelled(void) {
  cancel = g_cancellable_new(); g_cancellable_cancel(cancel);
  mode = 0; reset_counters(); run_open();
  g_assert_error(open_error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  assert_open_failed_cleanup();
  g_clear_error(&open_error); g_clear_object(&cancel);
}
static void claim_failure(void) {
  mode = 5; reset_counters(); run_open();
  g_assert_error(open_error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_BUSY);
  g_assert_cmpuint(reset_calls, ==, 1);
  g_assert_cmpuint(claim_calls, ==, 1);
  g_assert_cmpuint(release_calls, ==, 0);
  g_assert_cmpuint(packets, ==, 0);
  g_clear_error(&open_error);
}
static gboolean mark_dispatched(gpointer data) {
  *(gboolean *)data = TRUE;
  return G_SOURCE_REMOVE;
}
static void no_reentrancy(void) {
  gboolean dispatched = FALSE;
  mode = 1; reset_counters(); open_done = FALSE;
  g_idle_add(mark_dispatched, &dispatched);
  dev_open(device);
  g_assert_false(dispatched);
  g_assert_false(open_done);
  while (!open_done) g_main_context_iteration(NULL, TRUE);
  g_assert_true(dispatched);
  g_assert_no_error(open_error);
  g_assert_cmpuint(reset_calls, ==, 1);
  g_assert_cmpuint(claim_calls, ==, 1);
  g_assert_cmpuint(release_calls, ==, 0);
}
static void parser_atomic(void) {
  guint8 blob[148] = {0};
  guint32 count = 2, bytes = 140, features = 1;
  memcpy(blob, &count, 4); memcpy(blob+4, &bytes, 4); memcpy(blob+8, &features, 4);
  GPtrArray *into = g_ptr_array_new_with_free_func((GDestroyNotify)ft_features_free);
  g_assert_false(touches_deserialize(blob, sizeof blob, into));
  g_assert_cmpuint(into->len, ==, 0);
  g_ptr_array_unref(into);
}
static void parser_bounds(void) {
  guint8 blob[150] = {0};
  guint32 count = 1, bytes = 140, features = 1;
  memcpy(blob, &count, 4); memcpy(blob+4, &bytes, 4); memcpy(blob+8, &features, 4);
  GPtrArray *into = g_ptr_array_new_with_free_func((GDestroyNotify)ft_features_free);
  g_assert_true(touches_deserialize(blob, 148, into));
  g_assert_cmpuint(into->len, ==, 1);
  for (gsize len = 0; len < 148; ++len) {
    g_assert_false(touches_deserialize(blob, len, into));
    g_assert_cmpuint(into->len, ==, 1);
  }
  g_assert_false(touches_deserialize(blob, 149, into));
  bytes = 141; memcpy(blob+4, &bytes, 4);
  g_assert_false(touches_deserialize(blob, 149, into));
  bytes = 0xffffffff; memcpy(blob+4, &bytes, 4);
  g_assert_false(touches_deserialize(blob, sizeof blob, into));
  count = NR_ENROLL_STAGES+1; memcpy(blob, &count, 4);
  g_assert_false(touches_deserialize(blob, sizeof blob, into));
  count = 0; memcpy(blob, &count, 4);
  g_assert_false(touches_deserialize(blob, sizeof blob, into));
  g_assert_cmpuint(into->len, ==, 1);
  g_ptr_array_unref(into);
}
static void learning_retained(void) {
  guint8 blob[148] = {0};
  guint32 count = 1, bytes = 140, features = 1;
  memcpy(blob, &count, 4); memcpy(blob+4, &bytes, 4); memcpy(blob+8, &features, 4);
  g_autofree gchar *dir = g_dir_make_tmp("focaltech-learning-XXXXXX", NULL);
  g_setenv("FT_C652_STATE_DIR", dir, TRUE);
  g_autoptr(FpPrint) print = g_object_new(FP_TYPE_PRINT, "driver", "focaltech_c652", "device-id", "test", NULL);
  fpi_print_set_type(print, FPI_PRINT_RAW);
  GVariant *data = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, blob, sizeof blob, 1);
  g_object_set(print, "fpi-data", g_variant_new("(u@ay)", BLOB_VERSION, data), NULL);
  Gallery *gallery = gallery_from_print(print);
  g_assert_nonnull(gallery);
  g_assert_cmpuint(gallery->touches->len, ==, 1);
  g_autofree gchar *path = g_strdup(gallery->update_path);
  // Learning persists and is reloaded alongside the original enrollment.
  gallery_learn(gallery, g_ptr_array_index(gallery->touches, 0));
  gallery_free(gallery);
  gallery = gallery_from_print(print);
  g_assert_cmpuint(gallery->touches->len, ==, 2);
  g_assert_cmpuint(gallery->n_base, ==, 1);
  gallery_free(gallery);
  // A truncated update blob must not append a partial learned gallery.
  count = 2; memcpy(blob, &count, 4);
  g_assert_true(g_file_set_contents(path, (const char *)blob, sizeof blob, NULL));
  g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, "*corrupt update file*");
  gallery = gallery_from_print(print);
  g_test_assert_expected_messages();
  g_assert_cmpuint(gallery->touches->len, ==, 1);
  gallery_free(gallery);
  g_unsetenv("FT_C652_STATE_DIR");
  g_assert_cmpint(g_unlink(path), ==, 0);
  g_assert_cmpint(g_rmdir(dir), ==, 0);
}
static void reset_failure(void) {
  mode = 6; reset_counters(); run_open();
  g_assert_error(open_error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_IO);
  g_assert_cmpuint(reset_calls, ==, 1);
  g_assert_cmpuint(claim_calls, ==, 0);
  g_assert_cmpuint(release_calls, ==, 0);
  g_assert_cmpuint(packets, ==, 0);
  g_clear_error(&open_error);
}

int main(int argc, char **argv) {
  g_test_init(&argc, &argv, NULL);
  device = g_object_new(fpi_device_focaltech_c652_get_type(), NULL);
  g_test_add_func("/usb/continuous", continuous);
  g_test_add_func("/usb/quiet", quiet);
  g_test_add_func("/usb/unplug", unplug);
  g_test_add_func("/usb/deadline", deadline);
  g_test_add_func("/usb/cancel", cancelled);
  g_test_add_func("/usb/claim-failure", claim_failure);
  g_test_add_func("/usb/no-reentrancy", no_reentrancy);
  g_test_add_func("/parser/atomic", parser_atomic);
  g_test_add_func("/parser/bounds", parser_bounds);
  g_test_add_func("/storage/learning-retained", learning_retained);
  g_test_add_func("/usb/reset-failure", reset_failure);
  int result = g_test_run();
  g_object_unref(device);
  return result;
}
