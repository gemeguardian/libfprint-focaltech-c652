// SPDX-License-Identifier: LGPL-2.1-or-later
// Exercise the real capture code with a simulated USB transport and clock.
#include <drivers_api.h>
static gboolean mock_transfer(GUsbDevice *, guint8, guint8 *, gsize, gsize *, guint, GCancellable *, GError **);
static void mock_sleep(gulong);
#define g_usb_device_bulk_transfer mock_transfer
#define g_usleep mock_sleep
#include "../src/focaltech_c652.c"

static const int *states;
static size_t state_count, state_index;
static int command, captures, short_write, corrupt_status, pad;
static UsbLink usb_link = { .usb = NULL, .ep_in = EP_IN, .ep_out = EP_OUT };
static gulong slept;

static GCancellable *cancel_on_sleep;
static int cancel_endpoint, pending;
static guint transfers, drained;
static int split_image, image_offset;
static void mock_sleep(gulong us) {
  slept += us;
  if (cancel_on_sleep) g_cancellable_cancel(cancel_on_sleep);
}
static gboolean mock_transfer(GUsbDevice *usb, guint8 ep, guint8 *buf, gsize len,
                              gsize *got, guint timeout, GCancellable *c, GError **err)
{
  /* Model synchronous GUsb: cancellation is checked by the driver. */
  transfers++;
  if (c && ep == cancel_endpoint) g_cancellable_cancel(c);
  if (ep == usb_link.ep_in && command == -2) {
    g_set_error_literal(err, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE, "unplugged");
    return FALSE;
  }
  if (ep == usb_link.ep_in && command == -1) {
    if (pending) { pending = 0; drained++; *got = 32; return TRUE; }
    g_set_error_literal(err, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT, "quiet");
    return FALSE;
  }
  if (ep == usb_link.ep_out) {
    command = buf[3]; image_offset = 0; pending = 1; *got = len - (short_write ? 1 : 0); return TRUE;
  }
  g_assert_cmpuint(ep, ==, usb_link.ep_in);
  if (split_image && command == 0x81) {
    guint8 frame[FRAME_LEN] = {2, 0x28, 1, 4};
    frame[FRAME_LEN - 1] = 0x28 ^ 1 ^ 4;
    *got = MIN(len, MIN((gsize)64, sizeof(frame) - image_offset));
    memcpy(buf, frame + image_offset, *got);
    image_offset += *got;
    if (image_offset == 128) g_cancellable_cancel(c);
    return TRUE;
  }
  pending = 0;
  memset(buf, 0, len);
  buf[0] = 2; buf[3] = 4;
  if (command == 0x80) {
    g_assert_cmpuint(state_index, <, state_count);
    buf[2] = 2; buf[4] = states[state_index++];
    buf[5] = 0x02 ^ 0x04 ^ buf[4] ^ (corrupt_status ? 1 : 0);
    *got = 6 + pad;
  } else {
    captures++;
    if (len < FRAME_LEN) return FALSE;
    buf[1] = 0x28; buf[2] = 1; buf[FRAME_LEN - 1] = 0x28 ^ 1 ^ 4;
    *got = FRAME_LEN + pad;
  }
  return TRUE;
}

static void run_capture(const int *sequence, size_t n, int expected_captures)
{
  states = sequence; state_count = n; state_index = 0; captures = 0; slept = 0;
  guint16 pixels[FT_IMG_W * FT_IMG_H];
  g_autoptr(GError) err = NULL;
  usb_link.needs_drain = FALSE;
  g_assert_true(capture_touch(&usb_link, pixels, NULL, &err));
  g_assert_no_error(err);
  g_assert_cmpint(captures, ==, expected_captures);
  g_assert_cmpuint(state_index, ==, n);
}

int main(void)
{
  const int clean[] = {0, 0, 0, 1, 1};
  run_capture(clean, G_N_ELEMENTS(clean), 1);
  // 50 ms release debounce + 50 ms touch debounce + 150 ms settling.
  g_assert_cmpuint(slept, ==, 250000);
  const int latched[] = {1, 1, 0, 0, 0, 1, 1};
  run_capture(latched, G_N_ELEMENTS(latched), 3);
  const int bounce[] = {0, 1, 0, 0, 0, 1, 0, 1, 1};
  run_capture(bounce, G_N_ELEMENTS(bounce), 2);

  guint8 bad[] = {2, 0, 1, 4, 5}; // no finger-state byte
  g_assert_false(frame_ok(bad, sizeof bad));
  guint8 valid[] = {2, 0, 2, 4, 1, 7, 0};
  g_assert_true(frame_ok(valid, 6));
  g_assert_true(frame_ok(valid, 7));   // trailing padding (bcdDevice 20.03)
  valid[5] ^= 1;
  g_assert_false(frame_ok(valid, 7));  // checksum still checked
  valid[5] ^= 1;

  // Firmware variant: endpoints 0x01/0x82 and one padding byte per reply.
  usb_link.ep_in = 0x82; usb_link.ep_out = 0x01; pad = 1;
  run_capture(clean, G_N_ELEMENTS(clean), 1);
  usb_link.ep_in = EP_IN; usb_link.ep_out = EP_OUT; pad = 0;
  for (gsize i = 0; i < 6; ++i) g_assert_false(frame_ok(valid, i));

  g_autoptr(GError) err = NULL;
  short_write = 1;
  g_assert_cmpint(finger_state(&usb_link, NULL, &err), ==, -1);
  g_assert_error(err, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  short_write = 0; g_clear_error(&err);
  states = clean; state_index = 0; state_count = G_N_ELEMENTS(clean); corrupt_status = 1;
  g_assert_cmpint(finger_state(&usb_link, NULL, &err), ==, -1);
  g_assert_error(err, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  corrupt_status = 0; g_clear_error(&err);

  g_autoptr(GCancellable) cancel = g_cancellable_new();
  g_cancellable_cancel(cancel);
  guint16 pixels[FT_IMG_W * FT_IMG_H];
  g_assert_false(capture_touch(&usb_link, pixels, cancel, &err));
  g_assert_error(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&err);
  g_cancellable_reset(cancel);
  usb_link.needs_drain = FALSE;
  states = clean; state_count = G_N_ELEMENTS(clean); state_index = 0;
  cancel_on_sleep = cancel;
  g_assert_false(capture_touch(&usb_link, pixels, cancel, &err));
  g_assert_error(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint(state_index, ==, 1);
  cancel_on_sleep = NULL; g_clear_error(&err);

  for (int ep = 0; ep < 2; ++ep) {
    g_cancellable_reset(cancel);
    usb_link.needs_drain = FALSE;
    states = clean; state_count = G_N_ELEMENTS(clean); state_index = 0;
    cancel_endpoint = ep ? usb_link.ep_in : usb_link.ep_out;
    transfers = 0;
    g_assert_cmpint(finger_state(&usb_link, cancel, &err), ==, -1);
    g_assert_error(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint(transfers, ==, ep ? 2 : 1);
    g_assert_true(usb_link.needs_drain);
    g_clear_error(&err);
    // VerifyStart on the same link must drain before issuing another command.
    cancel_endpoint = 0;
    g_cancellable_reset(cancel);
    command = -1; drained = 0;
    states = clean; state_count = G_N_ELEMENTS(clean); state_index = 0;
    g_assert_true(capture_touch(&usb_link, pixels, cancel, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(drained, ==, ep ? 0 : 1);
    g_assert_false(usb_link.needs_drain);
  }
  // Cancellation between image packets leaves a partial frame to be drained.
  g_cancellable_reset(cancel);
  split_image = 1;
  guint8 frame[FRAME_LEN + 64];
  gsize got;
  g_assert_false(request(&usb_link, cmd_capture, sizeof cmd_capture,
                         frame, sizeof frame, &got, cancel, &err));
  g_assert_error(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpint(image_offset, ==, 128);
  g_assert_true(usb_link.needs_drain);
  g_clear_error(&err);
  split_image = 0;
  g_cancellable_reset(cancel);
  command = -1; drained = 0;
  states = clean; state_count = G_N_ELEMENTS(clean); state_index = 0;
  g_assert_true(capture_touch(&usb_link, pixels, cancel, &err));
  g_assert_no_error(err);
  g_assert_cmpuint(drained, ==, 1);
  g_assert_false(usb_link.needs_drain);

  // Failed recovery must not submit an OUT command on the dirty link.
  usb_link.needs_drain = TRUE; command = -2; transfers = 0; state_index = 0;
  g_assert_false(capture_touch(&usb_link, pixels, cancel, &err));
  g_assert_error(err, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE);
  g_assert_cmpuint(transfers, ==, 1);
  g_assert_cmpuint(state_index, ==, 0);
  g_assert_true(usb_link.needs_drain);
  g_clear_error(&err);
  puts("capture protocol tests passed");
}
