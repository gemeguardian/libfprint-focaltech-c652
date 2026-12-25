// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * libfprint TOD driver for the FocalTech fingerprint sensor, USB 2808:c652.
 *
 * The device delivers raw 64x80 images (see docs/PROTOCOL.md); matching is
 * done on the host by ftmatch (SIFT + RANSAC over a gallery of touches).
 *
 *  - enrol: NR_ENROLL_STAGES separate touches; each touch's features form
 *    the template stored by fprintd (FPI_PRINT_RAW, "fpi-data").
 *  - verify/identify: one touch, best inlier count against every gallery
 *    touch, accepted at >= threshold.
 *  - self-learning: high-confidence matches are saved in a side file (root only),
 *    capped at MAX_UPDATES extra touches.
 *
 * USB transfers and feature extraction run in a GTask worker thread so the
 * libfprint main loop stays responsive; all fpi_* calls happen in callbacks.
 */
#define FP_COMPONENT "focaltech_c652"

#include <drivers_api.h>
#include <glib/gstdio.h>
#include <errno.h>
#include "ftmatch.h"

/* Firmware variants expose different endpoints; detect them at open. */
#define EP_OUT 0x03
#define EP_IN  0x81
#define FRAME_LEN (3 + 1 + FT_IMG_W * FT_IMG_H * 2 + 1)

#define NR_ENROLL_STAGES   40     /* more touches = more fingertip coverage */
#define DEFAULT_THRESHOLD  6      /* impostors observed at <= 5 inliers */
#define UPDATE_MARGIN      2      /* learn touches scoring >= threshold + margin */
#define MAX_UPDATES        40
#define DUPLICATE_INLIERS  45     /* enrol touch nearly identical to previous one */
#define MIN_FEATURES       15
#define BLOB_VERSION       1
#define RELEASE_READINGS   3
#define RELEASE_POLL_US    25000
#define DRAIN_TIMEOUT_MS   250
#define MAX_DRAIN_BYTES    32768

static const guint8 cmd_status[]  = { 0x02, 0x00, 0x03, 0x80, 0x02, 0x01, 0x80 };
static const guint8 cmd_capture[] = { 0x02, 0x00, 0x01, 0x81, 0x80 };

typedef struct
{
  GUsbDevice *usb;
  guint8      ep_in, ep_out;
  gboolean    needs_drain;          /* interrupted request may leave a reply queued */
} UsbLink;

struct _FpiDeviceFocaltechC652
{
  FpDevice   parent;
  int        threshold;
  int        enroll_stage;
  GPtrArray *enroll_touches;        /* ft_features* */
  UsbLink    link;                  /* set in dev_open */
  guint8     drain_buf[64];
  gsize      drain_total;
  gint64     drain_deadline;
};

G_DECLARE_FINAL_TYPE (FpiDeviceFocaltechC652, fpi_device_focaltech_c652, FPI,
                      DEVICE_FOCALTECH_C652, FpDevice)
G_DEFINE_TYPE (FpiDeviceFocaltechC652, fpi_device_focaltech_c652, FP_TYPE_DEVICE)

/* ------------------------------------------------------------------ */
/* Gallery = list of touches, serialized as: u32 n, n * (u32 len, data) */

typedef struct
{
  GPtrArray *touches;               /* ft_features* */
  gchar     *update_path;           /* side file with learned touches, may be NULL */
  int        n_base;
} Gallery;

static void
gallery_free (Gallery *g)
{
  g_ptr_array_unref (g->touches);
  g_free (g->update_path);
  g_free (g);
}

static GBytes *
touches_serialize (GPtrArray *touches)
{
  GByteArray *b = g_byte_array_new ();
  guint32 n = touches->len;

  g_byte_array_append (b, (guint8 *) &n, 4);
  for (guint i = 0; i < touches->len; i++)
    {
      guint8 *data;
      guint32 len = ft_serialize (g_ptr_array_index (touches, i), &data);
      g_byte_array_append (b, (guint8 *) &len, 4);
      g_byte_array_append (b, data, len);
      free (data);
    }
  return g_byte_array_free_to_bytes (b);
}

static gboolean
touches_deserialize (const guint8 *data, gsize len, GPtrArray *into)
{
  guint32 n;
  gsize off = 4;
  g_autoptr(GPtrArray) parsed =
    g_ptr_array_new_with_free_func ((GDestroyNotify) ft_features_free);

  if (len < 4)
    return FALSE;
  memcpy (&n, data, 4);
  if (n == 0 || n > MAX (NR_ENROLL_STAGES, MAX_UPDATES))
    return FALSE;
  for (guint32 i = 0; i < n; i++)
    {
      guint32 tlen;
      ft_features *f;

      if (len - off < 4)
        return FALSE;
      memcpy (&tlen, data + off, 4);
      off += 4;
      gsize consumed = 0;
      if (tlen > len - off || !(f = ft_deserialize (data + off, tlen, &consumed)))
        return FALSE;
      g_ptr_array_add (parsed, f);
      if (consumed != tlen)
        return FALSE;
      off += tlen;
    }
  if (off != len)
    return FALSE;
  /* Commit only after the entire blob has been validated. */
  for (guint i = 0; i < parsed->len; i++)
    g_ptr_array_add (into, g_ptr_array_index (parsed, i));
  g_ptr_array_set_free_func (parsed, NULL);
  return TRUE;
}

static const gchar *
state_dir (void)
{
  const gchar *d = g_getenv ("FT_C652_STATE_DIR");   /* override for testing */

  return d ? d : "/var/lib/fprint/focaltech-c652";
}

static Gallery *
gallery_from_print (FpPrint *print)
{
  g_autoptr(GVariant) v = NULL;
  g_autoptr(GVariant) ay = NULL;
  const guint8 *data;
  gsize len;
  guint32 ver;
  Gallery *g;

  g_object_get (print, "fpi-data", &v, NULL);
  if (!v || !g_variant_is_of_type (v, G_VARIANT_TYPE ("(uay)")))
    return NULL;
  g_variant_get (v, "(u@ay)", &ver, &ay);
  if (ver != BLOB_VERSION)
    return NULL;
  data = g_variant_get_fixed_array (ay, &len, 1);

  g = g_new0 (Gallery, 1);
  g->touches = g_ptr_array_new_with_free_func ((GDestroyNotify) ft_features_free);
  if (!touches_deserialize (data, len, g->touches))
    {
      gallery_free (g);
      return NULL;
    }
  g->n_base = g->touches->len;

  /* learned touches live next to, not inside, the print */
  g_autofree gchar *hash = g_compute_checksum_for_data (G_CHECKSUM_SHA256, data, len);
  g->update_path = g_strdup_printf ("%s/%s.upd", state_dir (), hash);
  g_autofree guint8 *upd = NULL;
  gsize upd_len;
  if (g_file_get_contents (g->update_path, (gchar **) &upd, &upd_len, NULL))
    if (!touches_deserialize (upd, upd_len, g->touches))
      fp_warn ("ignoring corrupt update file %s", g->update_path);
  return g;
}

static void
gallery_learn (Gallery *g, ft_features *touch)
{
  g_autoptr(GPtrArray) upd = g_ptr_array_new ();
  g_autoptr(GBytes) blob = NULL;
  g_autoptr(GError) err = NULL;
  guint first;

  if (!g->update_path)
    return;
  /* keep the newest MAX_UPDATES learned touches (FIFO) */
  first = g->touches->len - g->n_base >= MAX_UPDATES ? g->n_base + 1 : g->n_base;
  for (guint i = first; i < g->touches->len; i++)
    g_ptr_array_add (upd, g_ptr_array_index (g->touches, i));
  g_ptr_array_add (upd, touch);
  blob = touches_serialize (upd);

  if (g_mkdir_with_parents (state_dir (), 0700) != 0 ||
      !g_file_set_contents_full (g->update_path, g_bytes_get_data (blob, NULL),
                                 g_bytes_get_size (blob),
                                 G_FILE_SET_CONTENTS_CONSISTENT, 0600, &err))
    fp_dbg ("template update not saved: %s", err ? err->message : g_strerror (errno));
  else
    fp_dbg ("template updated (%u learned touches)", upd->len);
}

/* ------------------------------------------------------------------ */
/* USB, run in the worker thread                                        */

/* GUsb's synchronous API does not implement GCancellable. Check it on both
 * sides of each bounded transfer so an abandoned verify can finish and release
 * its claim even when no finger is ever placed on the sensor. */
static gboolean
checked_bulk_transfer (GUsbDevice *usb, guint8 endpoint, guint8 *buf, gsize len,
                       gsize *got, guint timeout, GCancellable *cancel, GError **error)
{
  g_autoptr(GError) transfer_error = NULL;
  if (cancel && g_cancellable_set_error_if_cancelled (cancel, error))
    return FALSE;
  gboolean ok = g_usb_device_bulk_transfer (usb, endpoint, buf, len, got,
                                           timeout, cancel, &transfer_error);
  if (cancel && g_cancellable_set_error_if_cancelled (cancel, error))
    return FALSE;
  if (!ok)
    {
      g_propagate_error (error, g_steal_pointer (&transfer_error));
      return FALSE;
    }
  return TRUE;
}

static gboolean
request (UsbLink *l, const guint8 *cmd, gsize cmd_len, guint8 *buf, gsize size,
         gsize *got, GCancellable *c, GError **error)
{
  gsize n, total = 0;

  l->needs_drain = TRUE;
  if (!checked_bulk_transfer (l->usb, l->ep_out, (guint8 *) cmd, cmd_len, &n, 1000, c, error))
    return FALSE;
  if (n != cmd_len)
    {
      g_set_error_literal (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO, "short command write");
      return FALSE;
    }
  while (total < size)
    {
      if (!checked_bulk_transfer (l->usb, l->ep_in, buf + total, size - total, &n, 2000, c, error))
        return FALSE;
      if (n == 0)
        break;
      total += n;
      if (total >= 3 && total >= 3 + (gsize) ((buf[1] << 8) | buf[2]) + 1)
        break;
    }
  *got = total;
  l->needs_drain = FALSE;
  return TRUE;
}

static gboolean
frame_ok (const guint8 *b, gsize n)
{
  gsize len;
  guint8 x = 0;

  if (n < 6 || b[0] != 0x02)
    return FALSE;
  len = (b[1] << 8) | b[2];
  if (len < 2 || n < 3 + len + 1)       /* some firmware pads after the checksum */
    return FALSE;
  for (gsize i = 1; i < 3 + len; i++)
    x ^= b[i];
  return x == b[3 + len] && b[3] == 0x04;
}

/* Pending scan flag: 1 available, 0 clear, -1 error; not physical presence. */
static int
finger_state (UsbLink *l, GCancellable *c, GError **error)
{
  guint8 b[64];
  gsize n;

  if (!request (l, cmd_status, sizeof cmd_status, b, sizeof b, &n, c, error))
    return -1;
  if (!frame_ok (b, n) || n < 6 || b[4] > 1)
    {
      g_set_error_literal (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO, "invalid finger status frame");
      return -1;
    }
  return b[4] == 1;
}

static gboolean drain_stale_data (UsbLink *l, GCancellable *cancel, GError **error);

/* Clear pending scans, wait for a newly set flag, then read one image. */
static gboolean
capture_touch (UsbLink *l, guint16 *px, GCancellable *c, GError **error)
{
  guint8 frame[FRAME_LEN + 64];
  int stable = 0, f;
  gsize n;

  /* VerifyStop can interrupt a request mid-reply without releasing the device.
   * Recover on the next scan, using its new cancellable, before sending OUT. */
  if (l->needs_drain)
    {
      if (!drain_stale_data (l, c, error))
        return FALSE;
      l->needs_drain = FALSE;
    }

  /* Consume pending scans until the flag stays clear. This alone does not
   * prove a physical lift; the next phase still requires a newly set flag. */
  while (stable < RELEASE_READINGS)
    {
      if ((f = finger_state (l, c, error)) < 0)
        return FALSE;
      if (f == 1 && !request (l, cmd_capture, sizeof cmd_capture, frame, sizeof frame, &n, c, error))
        return FALSE;
      stable = f == 0 ? stable + 1 : 0;
      if (stable < RELEASE_READINGS)
        g_usleep (RELEASE_POLL_US);
    }
  for (stable = 0; stable < 2; )
    {
      if ((f = finger_state (l, c, error)) < 0)
        return FALSE;
      stable = f == 1 ? stable + 1 : 0;
      if (stable < 2)
        g_usleep (50000);
    }
  g_usleep (150000);                       /* let the finger settle flat */
  if (!request (l, cmd_capture, sizeof cmd_capture, frame, sizeof frame, &n, c, error))
    return FALSE;
  if (n < FRAME_LEN || !frame_ok (frame, n))
    {
      g_set_error (error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_GENERAL, "bad image frame (%zu bytes)", n);
      return FALSE;
    }
  for (int k = 0; k < FT_IMG_W * FT_IMG_H; k++)
    px[k] = frame[4 + 2 * k] | (frame[5 + 2 * k] << 8);
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* Scan job: capture + quality + features (+ scores against galleries)  */

typedef struct
{
  GPtrArray   *galleries;           /* Gallery*, may be empty (enrol) */
  int          quality;
  ft_features *feat;
  int          best_gallery;
  int          best_score;
} ScanJob;

static void
scan_job_free (ScanJob *j)
{
  g_ptr_array_unref (j->galleries);
  if (j->feat)
    ft_features_free (j->feat);
  g_free (j);
}

static void
scan_worker (GTask *task, gpointer source, gpointer data, GCancellable *c)
{
  FpDevice *dev = FP_DEVICE (source);
  ScanJob *j = data;
  GError *error = NULL;
  guint16 px[FT_IMG_W * FT_IMG_H];

  if (!capture_touch (&FPI_DEVICE_FOCALTECH_C652 (dev)->link, px, c, &error))
    {
      g_task_return_error (task, error);
      return;
    }
  j->feat = ft_extract_checked (px, &j->quality);
  if (j->quality == FT_Q_OK)
    {
      if (ft_feature_count (j->feat) < MIN_FEATURES)
        j->quality = FT_Q_FEW_FEATURES;
    }
  j->best_gallery = -1;
  j->best_score = 0;
  if (j->quality == FT_Q_OK)
    for (guint i = 0; i < j->galleries->len; i++)
      {
        Gallery *g = g_ptr_array_index (j->galleries, i);
        for (guint k = 0; k < g->touches->len; k++)
          {
            int s = ft_match_pair (g_ptr_array_index (g->touches, k), j->feat);
            if (s > j->best_score)
              {
                j->best_score = s;
                j->best_gallery = i;
              }
          }
      }
  g_task_return_boolean (task, TRUE);
}

static void
start_scan (FpDevice *dev, GPtrArray *galleries, GAsyncReadyCallback cb)
{
  ScanJob *j = g_new0 (ScanJob, 1);
  GTask *task = g_task_new (dev, fpi_device_get_cancellable (dev), cb, NULL);

  j->galleries = galleries ? galleries : g_ptr_array_new ();
  g_task_set_task_data (task, j, (GDestroyNotify) scan_job_free);
  fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NEEDED, FP_FINGER_STATUS_NONE);
  g_task_run_in_thread (task, scan_worker);
  g_object_unref (task);
}

static GError *
quality_retry (int quality)
{
  switch (quality)
    {
    case FT_Q_PARTIAL:      return fpi_device_retry_new (FP_DEVICE_RETRY_CENTER_FINGER);
    case FT_Q_LOW_CONTRAST: return fpi_device_retry_new (FP_DEVICE_RETRY_REMOVE_FINGER);
    default:                return fpi_device_retry_new (FP_DEVICE_RETRY_GENERAL);
    }
}

/* A scan finished. Returns the job, or NULL after handling a hard error /
 * cancellation (the action has then been completed). Retry-class errors are
 * returned through *retry. */
static ScanJob *
finish_scan (FpDevice *dev, GAsyncResult *res, GError **retry, GError **fatal)
{
  GError *error = NULL;

  fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NONE, FP_FINGER_STATUS_NEEDED);
  if (!g_task_propagate_boolean (G_TASK (res), &error))
    {
      if (error->domain == FP_DEVICE_RETRY)
        *retry = error;
      else
        *fatal = error;
      return NULL;
    }
  ScanJob *j = g_task_get_task_data (G_TASK (res));
  if (j->quality != FT_Q_OK)
    *retry = quality_retry (j->quality);
  return j;
}

/* ------------------------------------------------------------------ */
/* Enrol                                                                */

static void enroll_scan_cb (GObject *src, GAsyncResult *res, gpointer data);

static void
enroll_scan_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  FpDevice *dev = FP_DEVICE (src);
  FpiDeviceFocaltechC652 *self = FPI_DEVICE_FOCALTECH_C652 (dev);
  GError *retry = NULL, *fatal = NULL;
  ScanJob *j = finish_scan (dev, res, &retry, &fatal);

  if (fatal)
    {
      g_clear_pointer (&self->enroll_touches, g_ptr_array_unref);
      fpi_device_enroll_complete (dev, NULL, fatal);
      return;
    }
  if (!retry && self->enroll_touches->len > 0 &&
      ft_match_pair (g_ptr_array_index (self->enroll_touches, self->enroll_touches->len - 1),
                     j->feat) >= DUPLICATE_INLIERS)
    retry = fpi_device_retry_new_msg (FP_DEVICE_RETRY_CENTER_FINGER,
                                      "Touch a different part of your fingertip");
  if (retry)
    {
      fpi_device_enroll_progress (dev, self->enroll_stage, NULL, retry);
      start_scan (dev, NULL, enroll_scan_cb);
      return;
    }

  g_ptr_array_add (self->enroll_touches, g_steal_pointer (&j->feat));
  self->enroll_stage++;
  fpi_device_enroll_progress (dev, self->enroll_stage, NULL, NULL);
  if (self->enroll_stage < NR_ENROLL_STAGES)
    {
      start_scan (dev, NULL, enroll_scan_cb);
      return;
    }

  FpPrint *print;
  g_autoptr(GBytes) blob = touches_serialize (self->enroll_touches);
  fpi_device_get_enroll_data (dev, &print);
  fpi_print_set_type (print, FPI_PRINT_RAW);
  GVariant *ay = g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, g_bytes_get_data (blob, NULL),
                                            g_bytes_get_size (blob), 1);
  g_object_set (print, "fpi-data", g_variant_new ("(u@ay)", BLOB_VERSION, ay), NULL);
  fp_info ("enrolled %u touches, template %zu bytes", self->enroll_touches->len, g_bytes_get_size (blob));
  g_clear_pointer (&self->enroll_touches, g_ptr_array_unref);
  fpi_device_enroll_complete (dev, g_object_ref (print), NULL);
}

static void
dev_enroll (FpDevice *dev)
{
  FpiDeviceFocaltechC652 *self = FPI_DEVICE_FOCALTECH_C652 (dev);

  self->enroll_stage = 0;
  g_clear_pointer (&self->enroll_touches, g_ptr_array_unref);
  self->enroll_touches = g_ptr_array_new_with_free_func ((GDestroyNotify) ft_features_free);
  start_scan (dev, NULL, enroll_scan_cb);
}

/* ------------------------------------------------------------------ */
/* Verify / identify                                                    */

static void
match_scan_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  FpDevice *dev = FP_DEVICE (src);
  FpiDeviceFocaltechC652 *self = FPI_DEVICE_FOCALTECH_C652 (dev);
  gboolean identify = fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_IDENTIFY;
  GError *retry = NULL, *fatal = NULL;
  ScanJob *j = finish_scan (dev, res, &retry, &fatal);

  if (fatal)
    {
      if (identify)
        fpi_device_identify_complete (dev, fatal);
      else
        fpi_device_verify_complete (dev, fatal);
      return;
    }
  if (retry)
    {
      if (identify)
        {
          fpi_device_identify_report (dev, NULL, NULL, retry);
          fpi_device_identify_complete (dev, NULL);
        }
      else
        {
          fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, retry);
          fpi_device_verify_complete (dev, NULL);
        }
      return;
    }

  gboolean match = j->best_score >= self->threshold;
  fp_dbg ("best score %d (threshold %d) -> %s", j->best_score, self->threshold,
          match ? "match" : "no match");
  if (match && j->best_score >= self->threshold + UPDATE_MARGIN)
    gallery_learn (g_ptr_array_index (j->galleries, j->best_gallery), j->feat);

  if (identify)
    {
      GPtrArray *prints;
      fpi_device_get_identify_data (dev, &prints);
      fpi_device_identify_report (dev, match ? g_ptr_array_index (prints, j->best_gallery) : NULL,
                                  NULL, NULL);
      fpi_device_identify_complete (dev, NULL);
    }
  else
    {
      fpi_device_verify_report (dev, match ? FPI_MATCH_SUCCESS : FPI_MATCH_FAIL, NULL, NULL);
      fpi_device_verify_complete (dev, NULL);
    }
}

static void
dev_verify_identify (FpDevice *dev)
{
  GPtrArray *galleries = g_ptr_array_new_with_free_func ((GDestroyNotify) gallery_free);
  /* keep indices aligned with the prints array: unreadable prints get an empty gallery */
  g_autoptr(GPtrArray) single = NULL;
  GPtrArray *prints;

  if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_IDENTIFY)
    {
      fpi_device_get_identify_data (dev, &prints);
    }
  else
    {
      FpPrint *p;
      fpi_device_get_verify_data (dev, &p);
      single = g_ptr_array_new ();
      g_ptr_array_add (single, p);
      prints = single;
    }
  for (guint i = 0; i < prints->len; i++)
    {
      Gallery *g = gallery_from_print (g_ptr_array_index (prints, i));
      if (!g)
        {
          fp_warn ("print %u has no usable template data", i);
          g = g_new0 (Gallery, 1);
          g->touches = g_ptr_array_new ();
        }
      g_ptr_array_add (galleries, g);
    }
  start_scan (dev, galleries, match_scan_cb);
}

/* ------------------------------------------------------------------ */
/* Open / close                                                         */

/* Pick the bulk IN/OUT endpoints of interface 0, keeping the defaults if the
 * descriptors cannot be read. */
static void
find_endpoints (UsbLink *l, GUsbDevice *usb)
{
  g_autoptr(GPtrArray) ifaces = g_usb_device_get_interfaces (usb, NULL);

  l->usb = usb;
  l->ep_in = EP_IN;
  l->ep_out = EP_OUT;
  for (guint i = 0; ifaces && i < ifaces->len; i++)
    {
      GUsbInterface *iface = g_ptr_array_index (ifaces, i);
      g_autoptr(GPtrArray) eps = NULL;
      gboolean in_found = FALSE, out_found = FALSE;

      if (g_usb_interface_get_number (iface) != 0 || g_usb_interface_get_alternate (iface) != 0)
        continue;
      eps = g_usb_interface_get_endpoints (iface);
      for (guint k = 0; eps && k < eps->len; k++)
        {
          GUsbEndpoint *ep = g_ptr_array_index (eps, k);

          if (g_usb_endpoint_get_direction (ep) == G_USB_DEVICE_DIRECTION_DEVICE_TO_HOST && !in_found)
            {
              l->ep_in = g_usb_endpoint_get_address (ep);
              in_found = TRUE;
            }
          else if (g_usb_endpoint_get_direction (ep) == G_USB_DEVICE_DIRECTION_HOST_TO_DEVICE && !out_found)
            {
              l->ep_out = g_usb_endpoint_get_address (ep);
              out_found = TRUE;
            }
        }
      break;
    }
  fp_dbg ("using endpoints IN 0x%02x OUT 0x%02x", l->ep_in, l->ep_out);
}

static gboolean
drain_stale_data (UsbLink *l, GCancellable *cancel, GError **error)
{
  const gint64 deadline = g_get_monotonic_time () + DRAIN_TIMEOUT_MS * 1000;
  guint8 buf[64];
  gsize total = 0;

  while (total < MAX_DRAIN_BYTES)
    {
      g_autoptr(GError) transfer_error = NULL;
      gsize n = 0;
      gint64 remaining = deadline - g_get_monotonic_time ();
      if (cancel && g_cancellable_set_error_if_cancelled (cancel, error))
        return FALSE;
      if (remaining <= 0)
        break;
      guint timeout = MIN (100, MAX (1, remaining / 1000));
      if (!checked_bulk_transfer (l->usb, l->ep_in, buf, sizeof buf, &n,
                                       timeout, cancel, &transfer_error))
        {
          if (g_error_matches (transfer_error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT))
            return TRUE; /* Quiet endpoint: nothing left to drain. */
          g_propagate_error (error, g_steal_pointer (&transfer_error));
          return FALSE;
        }
      if (n == 0)
        return TRUE;
      total += n;
    }
  g_set_error_literal (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                       "USB endpoint did not become idle within the drain limit");
  return FALSE;
}

/* Never run synchronous g_usb_device_bulk_transfer() on the main thread:
 * libgusb spins a nested GMainLoop on the default context, which can dispatch
 * fprintd's _fprint_device_client_vanished() reentrantly while ACTION_CLAIM
 * is active and deadlock forever. Run reset/claim in a worker thread and drain
 * stale packets asynchronously using the same timeout and byte budget. */
static void
open_drain_fail (FpDevice *dev, GUsbDevice *usb, GError *error)
{
  g_usb_device_release_interface (usb, 0, 0, NULL);
  fpi_device_open_complete (dev, error);
  g_object_unref (dev);
}

static void open_drain_cb (GObject *src, GAsyncResult *res, gpointer user_data);

static void
open_drain_step (FpDevice *dev, GUsbDevice *usb)
{
  FpiDeviceFocaltechC652 *self = FPI_DEVICE_FOCALTECH_C652 (dev);
  GCancellable *cancel = fpi_device_get_cancellable (dev);
  GError *cancel_error = NULL;
  gint64 remaining = self->drain_deadline - g_get_monotonic_time ();
  guint timeout;

  if (cancel && g_cancellable_set_error_if_cancelled (cancel, &cancel_error))
    {
      open_drain_fail (dev, usb, cancel_error);
      return;
    }
  if (self->drain_total >= MAX_DRAIN_BYTES || remaining <= 0)
    {
      open_drain_fail (dev, usb,
                       g_error_new_literal (FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                            "USB endpoint did not become idle within the drain limit"));
      return;
    }
  timeout = MIN (100, MAX (1, remaining / 1000));
  g_usb_device_bulk_transfer_async (usb, self->link.ep_in,
                                    self->drain_buf, sizeof self->drain_buf,
                                    timeout, cancel, open_drain_cb, dev);
}

static void
open_drain_cb (GObject *src, GAsyncResult *res, gpointer user_data)
{
  FpDevice *dev = FP_DEVICE (user_data);
  FpiDeviceFocaltechC652 *self = FPI_DEVICE_FOCALTECH_C652 (dev);
  GUsbDevice *usb = G_USB_DEVICE (src);
  GCancellable *cancel = fpi_device_get_cancellable (dev);
  GError *cancel_error = NULL;
  g_autoptr(GError) transfer_error = NULL;
  gssize n = g_usb_device_bulk_transfer_finish (usb, res, &transfer_error);

  if (cancel && g_cancellable_set_error_if_cancelled (cancel, &cancel_error))
    {
      open_drain_fail (dev, usb, cancel_error);
      return;
    }
  if (n < 0)
    {
      if (g_error_matches (transfer_error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT))
        {
          self->link.needs_drain = FALSE;
          fpi_device_open_complete (dev, NULL);
          g_object_unref (dev);
          return;
        }
      open_drain_fail (dev, usb, g_steal_pointer (&transfer_error));
      return;
    }
  if (n == 0)
    {
      self->link.needs_drain = FALSE;
      fpi_device_open_complete (dev, NULL);
      g_object_unref (dev);
      return;
    }
  self->drain_total += (gsize) n;
  open_drain_step (dev, usb);
}

static void
open_worker (GTask *task, gpointer source, gpointer data, GCancellable *c)
{
  GUsbDevice *usb = fpi_device_get_usb_device (FP_DEVICE (source));
  GError *error = NULL;

  /* Preserve upstream reset recovery for wedged readers after resume/crash. */
  if (!g_usb_device_reset (usb, &error) ||
      !g_usb_device_claim_interface (usb, 0, 0, &error))
    {
      g_task_return_error (task, error);
      return;
    }
  g_task_return_boolean (task, TRUE);
}

static void
open_worker_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  FpDevice *dev = FP_DEVICE (src);
  FpiDeviceFocaltechC652 *self = FPI_DEVICE_FOCALTECH_C652 (dev);
  GUsbDevice *usb = fpi_device_get_usb_device (dev);
  GError *error = NULL;

  if (!g_task_propagate_boolean (G_TASK (res), &error))
    {
      fpi_device_open_complete (dev, error);
      return;
    }
  find_endpoints (&self->link, usb);
  self->drain_total = 0;
  self->drain_deadline = g_get_monotonic_time () + DRAIN_TIMEOUT_MS * 1000;
  open_drain_step (g_object_ref (dev), usb);
}

static void
dev_open (FpDevice *dev)
{
  GTask *task = g_task_new (dev, NULL, open_worker_cb, NULL);

  g_task_run_in_thread (task, open_worker);
  g_object_unref (task);
}

static void
dev_close (FpDevice *dev)
{
  GError *error = NULL;

  g_usb_device_release_interface (fpi_device_get_usb_device (dev), 0, 0, &error);
  fpi_device_close_complete (dev, error);
}

/* ------------------------------------------------------------------ */

static const FpIdEntry id_table[] = {
  { .vid = 0x2808, .pid = 0xc652 },
  { .vid = 0,      .pid = 0 },
};

static int
read_threshold (void)
{
  g_autoptr(GKeyFile) kf = g_key_file_new ();
  const gchar *env = g_getenv ("FT_C652_THRESHOLD");
  int t;

  if (env && (t = atoi (env)) > 0)
    return t;
  if (g_key_file_load_from_file (kf, "/etc/libfprint-focaltech-c652.conf", 0, NULL) &&
      (t = g_key_file_get_integer (kf, "matcher", "threshold", NULL)) > 0)
    return t;
  return DEFAULT_THRESHOLD;
}

static void
fpi_device_focaltech_c652_init (FpiDeviceFocaltechC652 *self)
{
  self->threshold = read_threshold ();
}

static void
fpi_device_focaltech_c652_finalize (GObject *obj)
{
  g_clear_pointer (&FPI_DEVICE_FOCALTECH_C652 (obj)->enroll_touches, g_ptr_array_unref);
  G_OBJECT_CLASS (fpi_device_focaltech_c652_parent_class)->finalize (obj);
}

static void
fpi_device_focaltech_c652_class_init (FpiDeviceFocaltechC652Class *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  G_OBJECT_CLASS (klass)->finalize = fpi_device_focaltech_c652_finalize;
  dev_class->id = "focaltech_c652";
  dev_class->full_name = "FocalTech Fingerprint Sensor (2808:c652, open source)";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = NR_ENROLL_STAGES;
  dev_class->temp_hot_seconds = -1;       /* no thermal model needed */

  dev_class->open = dev_open;
  dev_class->close = dev_close;
  dev_class->enroll = dev_enroll;
  dev_class->verify = dev_verify_identify;
  dev_class->identify = dev_verify_identify;

  fpi_device_class_auto_initialize_features (dev_class);
}

/* Entry point looked up by libfprint's TOD loader. */
G_MODULE_EXPORT GType
fpi_tod_shared_driver_get_type (void)
{
  return fpi_device_focaltech_c652_get_type ();
}
