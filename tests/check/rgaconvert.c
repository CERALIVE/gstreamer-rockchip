#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <gmodule.h>
#include <gst/allocators/gstdmabuf.h>
#include <gst/check/gstcheck.h>
#include <gst/check/gstharness.h>
#include <gst/video/gstvideometa.h>
#include <gst/video/gstvideopool.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <rga/im2d.h>

#include "../../gst/rockchiprga/gstrgaconvert.h"
#include "../../gst/rockchipmpp/gstmpprgatuple.h"
/* The existing eventfd/pipe fences supply real poll readiness. Only the
 * sync_file ioctl is mocked, independently of readiness, for this test binary.
 * Atomics also cover the element-independent reaper; no FakeRga is retained. */
static gint fake_sync_status = 1;
static gint fake_sync_errno;
static gint fake_sync_interrupts;
static gint fake_sync_queries;
static gint fake_sync_last_fd = -1;
static gint fake_device_fd = -1;
static gint fake_device_open_errno = ENOENT;
static gint fake_device_ioctl_errno;
static guint fake_device_opens, fake_device_ioctls;
static GstMppRgaDriverVersion fake_device_version;
static IM_STATUS fake_core_status = IM_STATUS_SUCCESS;
static IM_STATUS fake_priority_status = IM_STATUS_SUCCESS;
static IM_STATUS fake_improcess_status = IM_STATUS_SUCCESS;
/* A test can hold the next fence query open: that query reports it is
 * held, then waits until the test releases it. Later queries pass. */
static GMutex sync_hold_lock;
static GCond sync_hold_cond;
static gboolean sync_hold, sync_held;

static int
fake_sync_ioctl (int fd, unsigned long request, void *arg)
{
  struct sync_file_info *info = arg;
  struct sync_file_info empty = { 0, };

  if (request == _IOR ('r', 1, GstMppRgaDriverVersion) && fake_device_fd >= 0) {
    struct stat asked, device;

    /* The query goes to the descriptor the probe opened on the device. */
    fail_unless_equals_int (fstat (fd, &asked), 0);
    fail_unless_equals_int (fstat (fake_device_fd, &device), 0);
    fail_unless (asked.st_ino == device.st_ino && asked.st_dev == device.st_dev);
    fake_device_ioctls++;
    if (fake_device_ioctl_errno) {
      errno = fake_device_ioctl_errno;
      return -1;
    }
    *(GstMppRgaDriverVersion *) arg = fake_device_version;
    return 0;
  }
  if (request != SYNC_IOC_FILE_INFO)
    return ioctl (fd, request, arg);
  fail_unless (memcmp (info, &empty, sizeof empty) == 0);
  g_atomic_int_set (&fake_sync_last_fd, fd);
  g_atomic_int_inc (&fake_sync_queries);
  g_mutex_lock (&sync_hold_lock);
  if (sync_hold) {
    sync_hold = FALSE;
    sync_held = TRUE;
    g_cond_broadcast (&sync_hold_cond);
    while (sync_held)
      g_cond_wait (&sync_hold_cond, &sync_hold_lock);
  }
  g_mutex_unlock (&sync_hold_lock);
  if (g_atomic_int_compare_and_exchange (&fake_sync_interrupts, 1, 0)) {
    errno = EINTR;
    return -1;
  }
  if (g_atomic_int_get (&fake_sync_errno)) {
    errno = g_atomic_int_get (&fake_sync_errno);
    return -1;
  }
  info->status = g_atomic_int_get (&fake_sync_status);
  info->num_fences = 1;
  return 0;
}

/* Descriptor ledger. While a scenario tracks, every descriptor the fixture
 * or the converter opens or duplicates gets an entry with a generation, and
 * every close is counted against that entry.
 *
 * The converter and the fakes are linked into this executable, so their
 * close, dup and fcntl calls come here. A number closed here is parked on
 * an O_PATH placeholder until the scenario ends, so no later open can
 * recycle it: a second close, read or write can only refer to that old
 * generation and fails with EBADF, as a stale descriptor would.
 *
 * A frame, tile or scratch descriptor is owned by its GstMemory, which
 * closes it from the allocator library when the memory is freed. That free
 * is the owner's single close. Its number can then be reused, so a
 * displaced generation moves to the history and is still checked. */
typedef enum
{
  LEDGER_UNTRACKED,
  LEDGER_OPEN,
  LEDGER_CLOSED,
} LedgerState;

typedef struct
{
  LedgerState state;
  guint generation;
  const gchar *kind;
  gboolean owned;
  gboolean parked;
  guint closes;
  guint closes_while_owned;
  gint fd;
} LedgerEntry;

static GMutex ledger_lock;
static LedgerEntry ledger[1024];
static LedgerEntry ledger_history[256];
static guint ledger_history_count;
static gint ledger_tracking;
static guint ledger_generation;
static gint ledger_placeholder = -1;

int
close (int fd)
{
  LedgerEntry *entry;
  gint ret = 0;

  if (!g_atomic_int_get (&ledger_tracking))
    return syscall (SYS_close, fd);
  g_mutex_lock (&ledger_lock);
  if (fd < 0 || fd >= (gint) G_N_ELEMENTS (ledger) ||
      ledger[fd].state == LEDGER_UNTRACKED ||
      (ledger[fd].state == LEDGER_CLOSED && !ledger[fd].parked)) {
    g_mutex_unlock (&ledger_lock);
    return syscall (SYS_close, fd);
  }
  entry = &ledger[fd];
  entry->closes++;
  if (entry->state == LEDGER_OPEN) {
    entry->closes_while_owned += entry->owned;
    entry->state = LEDGER_CLOSED;
    entry->parked = TRUE;
    ret = syscall (SYS_dup3, ledger_placeholder, fd, O_CLOEXEC) < 0 ? -1 : 0;
  } else {
    errno = EBADF;
    ret = -1;
  }
  g_mutex_unlock (&ledger_lock);
  return ret;
}

static void
ledger_track (gint fd, const gchar * kind, gboolean owned)
{
  gboolean fresh, room = TRUE;

  if (!g_atomic_int_get (&ledger_tracking))
    return;
  fail_unless (fd >= 0 && fd < (gint) G_N_ELEMENTS (ledger), "%s descriptor %d",
      kind, fd);
  g_mutex_lock (&ledger_lock);
  fresh = ledger[fd].state != LEDGER_OPEN;
  if (ledger[fd].state != LEDGER_UNTRACKED) {
    room = ledger_history_count < G_N_ELEMENTS (ledger_history);
    if (room)
      ledger_history[ledger_history_count++] = ledger[fd];
  }
  ledger[fd] = (LedgerEntry) {LEDGER_OPEN, ++ledger_generation, kind, owned,
    FALSE, 0, 0, fd};
  g_mutex_unlock (&ledger_lock);
  fail_unless (fresh, "%s descriptor %d reuses a number still open", kind, fd);
  fail_unless (room, "descriptor history is full");
}

/* The owning GstMemory is being freed and closes its descriptor next. */
static void
ledger_disown (gint fd)
{
  LedgerEntry *entry;

  if (!g_atomic_int_get (&ledger_tracking) || fd < 0 ||
      fd >= (gint) G_N_ELEMENTS (ledger))
    return;
  g_mutex_lock (&ledger_lock);
  entry = &ledger[fd];
  if (entry->state != LEDGER_UNTRACKED && entry->owned) {
    entry->owned = FALSE;
    entry->closes++;
    entry->state = LEDGER_CLOSED;
    entry->parked = FALSE;
  }
  g_mutex_unlock (&ledger_lock);
}

static void
ledger_memory_freed (gpointer fd, GstMiniObject * memory)
{
  (void) memory;
  ledger_disown (GPOINTER_TO_INT (fd));
}

static void
ledger_own (gint fd, const gchar * kind, GstMemory * memory)
{
  if (!g_atomic_int_get (&ledger_tracking))
    return;
  ledger_track (fd, kind, TRUE);
  gst_mini_object_weak_ref (GST_MINI_OBJECT (memory), ledger_memory_freed,
      GINT_TO_POINTER (fd));
}

static void
ledger_copy (gint from, gint to)
{
  gboolean tracked;

  if (!g_atomic_int_get (&ledger_tracking) || from < 0 ||
      from >= (gint) G_N_ELEMENTS (ledger))
    return;
  g_mutex_lock (&ledger_lock);
  tracked = ledger[from].state == LEDGER_OPEN;
  g_mutex_unlock (&ledger_lock);
  if (tracked)
    ledger_track (to, "copy", FALSE);
}

int
dup (int fd)
{
  gint copy = syscall (SYS_dup, fd);

  if (copy >= 0)
    ledger_copy (fd, copy);
  return copy;
}

/* With 64-bit file offsets this definition is the fcntl64 the converter's
 * import cache calls to duplicate a buffer's descriptor. */
int
fcntl (int fd, int cmd, ...)
{
  va_list args;
  gpointer arg;
  gint ret;

  va_start (args, cmd);
  arg = va_arg (args, gpointer);
  va_end (args);
  ret = syscall (SYS_fcntl, fd, cmd, arg);
  if (ret >= 0 && (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC))
    ledger_copy (fd, ret);
  return ret;
}

static void
ledger_begin (void)
{
  ledger_placeholder = open ("/", __O_PATH | O_CLOEXEC);
  fail_unless (ledger_placeholder >= 0);
  memset (ledger, 0, sizeof ledger);
  ledger_history_count = 0;
  g_atomic_int_set (&ledger_tracking, 1);
}

static LedgerEntry
ledger_entry (gint fd)
{
  LedgerEntry entry;

  fail_unless (fd >= 0 && fd < (gint) G_N_ELEMENTS (ledger));
  g_mutex_lock (&ledger_lock);
  entry = ledger[fd];
  g_mutex_unlock (&ledger_lock);
  return entry;
}

/* Call once every owner is gone. Every tracked descriptor must have been
 * closed exactly once, and never while its buffer still owned it. Returns
 * the number of descriptors the scenario opened. */
static void
ledger_check (const LedgerEntry * entry)
{
  fail_unless (entry->state == LEDGER_CLOSED,
      "%s descriptor %d (generation %u) was never closed", entry->kind,
      entry->fd, entry->generation);
  fail_unless (entry->closes == 1,
      "%s descriptor %d (generation %u) was closed %u times", entry->kind,
      entry->fd, entry->generation, entry->closes);
  fail_unless (entry->closes_while_owned == 0,
      "%s descriptor %d (generation %u) was closed while its buffer owned it",
      entry->kind, entry->fd, entry->generation);
}

static guint
ledger_finish (void)
{
  guint count = ledger_history_count;

  g_atomic_int_set (&ledger_tracking, 0);
  for (guint i = 0; i < ledger_history_count; i++)
    ledger_check (&ledger_history[i]);
  for (gint fd = 0; fd < (gint) G_N_ELEMENTS (ledger); fd++) {
    if (ledger[fd].state == LEDGER_UNTRACKED)
      continue;
    count++;
    ledger_check (&ledger[fd]);
    if (ledger[fd].parked)
      syscall (SYS_close, fd);
    ledger[fd].state = LEDGER_UNTRACKED;
  }
  ledger_history_count = 0;
  syscall (SYS_close, ledger_placeholder);
  ledger_placeholder = -1;
  return count;
}

/* Capture the actual health key at admission, before the hardware callback
 * loses it. Concurrent submissions must not overwrite each other's keys. */
static _Thread_local GstMppRgaTupleKey admitted;

static gboolean
observe_admission (GstMppRgaTupleTable *table, const GstMppRgaTupleKey *key)
{
  admitted = *key;
  return gst_mpp_rga_tuple_should_try (table, key);
}

/* The real probe opens /dev/rga. Here it opens a copy of fake_device_fd, or
 * fails with fake_device_open_errno when there is no fake device. */
static int
fake_device_open (const char *path, int flags, ...)
{
  fail_unless_equals_string (path, "/dev/rga");
  fail_unless_equals_int (flags, O_RDWR | O_CLOEXEC);
  if (fake_device_fd < 0) {
    errno = fake_device_open_errno;
    return -1;
  }
  fake_device_opens++;
  return dup (fake_device_fd);
}

/* librga releases differ in whether they export improcessOpt. A test can
 * decide the answer instead of taking the installed library's. */
static gboolean symbol_forced;
static gpointer forced_symbol;

static gboolean
fake_module_symbol (GModule * module, const gchar * name, gpointer * symbol)
{
  fail_unless_equals_string (name, "improcessOpt");
  if (!symbol_forced)
    return g_module_symbol (module, name, symbol);
  *symbol = forced_symbol;
  return forced_symbol != NULL;
}

/* Exercise the real im2d submission below the injected hardware probe. */
#undef GST_CAT_DEFAULT
#define g_module_symbol fake_module_symbol
#define ioctl fake_sync_ioctl
#define open(...) fake_device_open (__VA_ARGS__)
#define gst_mpp_rga_tuple_should_try observe_admission
#include "../../gst/rockchipmpp/gstmpprgabackend.c"
#undef gst_mpp_rga_tuple_should_try
#undef g_module_symbol
#undef ioctl
#undef open
#undef GST_CAT_DEFAULT
#define GST_CAT_DEFAULT check_debug

static rga_buffer_t submitted_src;
static rga_buffer_t submitted_dst;
static guint submitted_calls;
static gint submitted_interp;
static gint submitted_usage;
static im_rect submitted_srect;
static im_rect submitted_drect;
static guint legacy_calls;
static rga_buffer_t submitted_pat;
static im_rect submitted_prect;
static guint64 configured_core = G_MAXUINT64;
static guint64 configured_priority = G_MAXUINT64;
static GMutex import_lock;
static gint imported_fds[32768];
static guint import_calls, release_calls, outstanding_imports, peak_imports;
static guint failed_imports;
static im_handle_param_t imported_params[32768];
/* The descriptor number each import was handed, as passed. */
static gint imported_numbers[32768];
static gboolean imported_cloexec[32768];

rga_buffer_handle_t
importbuffer_fd (int fd, im_handle_param_t * param)
{
  guint handle;

  fail_unless (param->width > 0 && param->height > 0);
  g_mutex_lock (&import_lock);
  if (failed_imports) {
    failed_imports--;
    g_mutex_unlock (&import_lock);
    return 0;
  }
  handle = ++import_calls;
  fail_unless (handle < G_N_ELEMENTS (imported_fds));
  imported_numbers[handle] = fd;
  imported_fds[handle] = dup (fd);
  imported_params[handle] = *param;
  imported_cloexec[handle] = (fcntl (fd, F_GETFD) & FD_CLOEXEC) != 0;
  fail_unless (imported_fds[handle] >= 0);
  outstanding_imports++;
  peak_imports = MAX (peak_imports, outstanding_imports);
  g_mutex_unlock (&import_lock);
  return handle;
}

IM_STATUS
releasebuffer_handle (rga_buffer_handle_t handle)
{
  g_mutex_lock (&import_lock);
  fail_unless (handle > 0 && handle <= import_calls);
  fail_unless (imported_fds[handle] >= 0, "double release: %u", handle);
  fail_unless_equals_int (close (imported_fds[handle]), 0);
  imported_fds[handle] = -1;
  release_calls++;
  outstanding_imports--;
  g_mutex_unlock (&import_lock);
  return IM_STATUS_SUCCESS;
}

rga_buffer_t
wrapbuffer_handle_t (rga_buffer_handle_t handle, int width, int height,
    int wstride, int hstride, int format)
{
  rga_buffer_t buffer = { 0, };

  buffer.handle = handle;
  buffer.width = width;
  buffer.height = height;
  buffer.wstride = wstride;
  buffer.hstride = hstride;
  buffer.format = format;
  return buffer;
}

static IM_STATUS
fake_process_opt (rga_buffer_t src, rga_buffer_t dst, rga_buffer_t pat,
    im_rect srect, im_rect drect, im_rect prect, int acquire, int *release,
    im_opt_t *opt, int usage)
{
  fail_unless_equals_int (acquire, -1);
  fail_unless (release == NULL);
  fail_unless (opt != NULL);
  fail_unless_equals_int (opt->version, RGA_CURRENT_API_HEADER_VERSION);
  fail_unless (usage & IM_SYNC);
  submitted_interp = opt->interp;
  return improcess (src, dst, pat, srect, drect, prect, usage);
}

int
c_RkRgaInit (void)
{
  return 0;
}

int
c_RkRgaBlit (rga_info_t * src, rga_info_t * dst, rga_info_t * src1)
{
  legacy_calls++;
  (void) src;
  (void) dst;
  (void) src1;
  return 0;
}

rga_buffer_t
wrapbuffer_fd_t (int fd, int width, int height, int wstride, int hstride,
    int format)
{
  rga_buffer_t buffer = { 0, };

  buffer.fd = fd;
  buffer.width = width;
  buffer.height = height;
  buffer.wstride = wstride;
  buffer.hstride = hstride;
  buffer.format = format;
  return buffer;
}

IM_STATUS
imconfig (IM_CONFIG_NAME name, uint64_t value)
{
  (void) name;
  (void) value;
  if (name == IM_CONFIG_SCHEDULER_CORE)
    configured_core = value;
  else if (name == IM_CONFIG_PRIORITY)
    configured_priority = value;
  if (name == IM_CONFIG_SCHEDULER_CORE && fake_core_status != IM_STATUS_SUCCESS) {
    errno = ENODEV;
    return fake_core_status;
  }
  if (name == IM_CONFIG_PRIORITY && fake_priority_status != IM_STATUS_SUCCESS) {
    errno = EPERM;
    return fake_priority_status;
  }
  return IM_STATUS_SUCCESS;
}

IM_STATUS
improcess (rga_buffer_t src, rga_buffer_t dst, rga_buffer_t pat,
    im_rect src_rect, im_rect dst_rect, im_rect pat_rect, int usage)
{
  submitted_src = src;
  submitted_dst = dst;
  submitted_calls++;
  submitted_usage = usage;
  submitted_srect = src_rect;
  submitted_drect = dst_rect;
  submitted_pat = pat;
  submitted_prect = pat_rect;
  if (src.handle || dst.handle) {
    guint8 value;

    fail_unless (src.handle && dst.handle);
    g_mutex_lock (&import_lock);
    fail_unless (imported_fds[src.handle] >= 0);
    fail_unless (imported_fds[dst.handle] >= 0);
    fail_unless_equals_int (pread (imported_fds[src.handle], &value, 1, 0), 1);
    fail_unless_equals_int (pwrite (imported_fds[dst.handle], &value, 1, 0), 1);
    g_mutex_unlock (&import_lock);
  }
  (void) pat;
  (void) src_rect;
  (void) pat_rect;
  (void) usage;
  if (fake_improcess_status != IM_STATUS_SUCCESS)
    return fake_improcess_status;
  return IM_STATUS_SUCCESS;
}

#define FAKE_RGA_MAX_FENCES 16

typedef struct
{
  gboolean available;
  gint process_result;
  guint process_calls;
  gboolean submit_im2d;
  gboolean async_im2d;
  gint process_errno;
  gboolean copy_pixels;
  gboolean fence_at_zero;
  GstMppRgaIm2dRequest last_request;
  GstMppRgaIm2dRequest jobs[5];
  GstMppRgaTupleKey keys[5];
  gboolean asynchronous[5];
  guint job_count;
  guint fail_job;
  guint flush_job;
  GstBaseTransform *flush_target;
  gboolean flush_before_async;
  gboolean async_supported;
  gboolean unsignalled;
  gboolean missing_fence;
  gboolean block_submit;
  gint submit_entered;
  gint submit_release;
  gint async_result;
  guint process_async_calls;
  guint fences_handed_out;
  gint fences[FAKE_RGA_MAX_FENCES];
} FakeRga;

typedef struct
{
  GstRgaConvert *convert;
  GstMppRgaBackend *backend;
} TestConvert;

static gboolean
fake_probe (gpointer user_data, GstMppRgaDriverVersion * version,
    gint * error_number)
{
  FakeRga *fake = user_data;

  if (!fake->available) {
    *error_number = ENOENT;
    return FALSE;
  }
  version->major = 1;
  version->minor = 3;
  version->revision = 11;
  g_strlcpy (version->string, "1.3.11", sizeof (version->string));
  return TRUE;
}

static gint
fake_init (gpointer user_data)
{
  (void) user_data;
  return 0;
}

static gint
fake_blit (rga_info_t * src, rga_info_t * dst, gpointer user_data)
{
  (void) src;
  (void) dst;
  (void) user_data;
  return 0;
}

static void
inject_flush_pair (GstBaseTransform *base)
{
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);

  klass->sink_event (base, gst_event_new_flush_start ());
  klass->sink_event (base, gst_event_new_flush_stop (TRUE));
}

static void
record_request (FakeRga *fake, const GstMppRgaIm2dRequest *request,
    gboolean asynchronous)
{
  guint index = fake->job_count;

  if (index < G_N_ELEMENTS (fake->jobs)) {
    fake->keys[index] = admitted;
    fake->asynchronous[index] = asynchronous;
    fake->jobs[index] = *request;
    fake->job_count++;
  }
}

static rga_buffer_t seam_src[8], seam_dst[8];
static guint seam_calls;

static void
check_wrapped (const rga_buffer_t * actual, guint handle, gint fd, gint width,
    gint height, gint wstride, gint hstride, gint format, gint color_space)
{
  fail_unless_equals_int (actual->handle, handle);
  fail_unless_equals_int (actual->fd, handle ? 0 : fd);
  fail_unless (actual->vir_addr == NULL && actual->phy_addr == NULL);
  fail_unless_equals_int (actual->width, width);
  fail_unless_equals_int (actual->height, height);
  fail_unless_equals_int (actual->wstride, wstride);
  fail_unless_equals_int (actual->hstride, hstride);
  fail_unless_equals_int (actual->format, format);
  fail_unless_equals_int (actual->color_space_mode, color_space);
}

/* What reached improcess must be exactly what the request describes, field
 * by field: both wrapped buffers, both rectangles, an empty pattern, the
 * usage with the submission mode, interpolation, core mask and priority. */
static void
check_submitted (const GstMppRgaIm2dRequest * r, gint mode)
{
  check_wrapped (&submitted_src, r->src_handle, r->src_fd, r->src_width,
      r->src_height, r->src_wstride, r->src_hstride, r->src_format,
      r->src_color_space_mode);
  check_wrapped (&submitted_dst, r->dst_handle, r->dst_fd, r->dst_width,
      r->dst_height, r->dst_wstride, r->dst_hstride, r->dst_format,
      r->dst_color_space_mode);
  if (!r->dst_handle)
    fail_unless (submitted_dst.fd != submitted_src.fd,
        "destination FD %d is the source FD", submitted_dst.fd);
  fail_unless_equals_int (submitted_srect.x, r->src_x);
  fail_unless_equals_int (submitted_srect.y, r->src_y);
  fail_unless_equals_int (submitted_srect.width, r->src_rect_width);
  fail_unless_equals_int (submitted_srect.height, r->src_rect_height);
  fail_unless_equals_int (submitted_drect.x, r->dst_x);
  fail_unless_equals_int (submitted_drect.y, r->dst_y);
  fail_unless_equals_int (submitted_drect.width, r->dst_rect_width);
  fail_unless_equals_int (submitted_drect.height, r->dst_rect_height);
  check_wrapped (&submitted_pat, 0, 0, 0, 0, 0, 0, 0, 0);
  fail_unless (submitted_prect.x == 0 && submitted_prect.y == 0 &&
      submitted_prect.width == 0 && submitted_prect.height == 0);
  fail_unless_equals_int (submitted_usage, r->usage | mode);
  if (rga_process_opt)
    fail_unless_equals_int (submitted_interp, r->interp);
  fail_unless_equals_uint64 (configured_core,
      r->core_mask ? r->core_mask : G_MAXUINT64);
  fail_unless_equals_uint64 (configured_priority, (guint64) r->priority);
  if (seam_calls < G_N_ELEMENTS (seam_src)) {
    seam_src[seam_calls] = submitted_src;
    seam_dst[seam_calls] = submitted_dst;
  }
  seam_calls++;
}

static IM_STATUS
fake_process_opt_async (rga_buffer_t src, rga_buffer_t dst, rga_buffer_t pat,
    im_rect srect, im_rect drect, im_rect prect, int acquire, int *release,
    im_opt_t *opt, int usage)
{
  fail_unless_equals_int (acquire, -1);
  fail_unless (release != NULL);
  fail_unless_equals_int (*release, -1);
  fail_unless (opt != NULL);
  fail_unless_equals_int (opt->version, RGA_CURRENT_API_HEADER_VERSION);
  fail_unless (usage & IM_ASYNC);
  fail_if (usage & IM_SYNC);
  submitted_interp = opt->interp;
  *release = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  fail_unless (*release >= 0);
  ledger_track (*release, "fence", FALSE);
  return improcess (src, dst, pat, srect, drect, prect, usage);
}

/* Stands in for the pixels RGA would write: the first and last byte of
 * the destination become the inverted first and last byte of the source. */
static void
copy_edge_bytes (const GstMppRgaIm2dRequest * request)
{
  struct stat src, dst;
  guint8 edge[2];

  fail_unless_equals_int (fstat (request->src_fd, &src), 0);
  fail_unless_equals_int (fstat (request->dst_fd, &dst), 0);
  fail_unless_equals_int (pread (request->src_fd, edge, 1, 0), 1);
  fail_unless_equals_int (pread (request->src_fd, edge + 1, 1, src.st_size - 1),
      1);
  edge[0] ^= 0xff;
  edge[1] ^= 0xff;
  fail_unless_equals_int (pwrite (request->dst_fd, edge, 1, 0), 1);
  fail_unless_equals_int (pwrite (request->dst_fd, edge + 1, 1,
          dst.st_size - 1), 1);
}

static gint
fake_process (const GstMppRgaIm2dRequest * request, gpointer user_data)
{
  FakeRga *fake = user_data;

  fake->process_calls++;
  errno = fake->process_errno;
  fake->last_request = *request;
  record_request (fake, request, FALSE);
  if (fake->job_count == fake->fail_job)
    return IM_STATUS_FAILED;
  if (fake->job_count == fake->flush_job)
    inject_flush_pair (fake->flush_target);
  if (fake->submit_im2d) {
    configured_core = configured_priority = G_MAXUINT64;
    gint status = gst_mpp_rga_real_process (request, NULL);

    fail_unless_equals_int (submitted_drect.x, request->dst_x);
    fail_unless_equals_int (submitted_drect.y, request->dst_y);
    fail_unless_equals_int (submitted_drect.width, request->dst_rect_width);
    fail_unless_equals_int (submitted_drect.height, request->dst_rect_height);
    check_submitted (request, IM_SYNC);
    return status;
  }
  if (fake->copy_pixels)
    copy_edge_bytes (request);
  return fake->process_result;
}

static gboolean
fake_async_supported (gpointer user_data)
{
  FakeRga *fake = user_data;

  if (fake->flush_before_async) {
    fake->flush_before_async = FALSE;
    inject_flush_pair (fake->flush_target);
  }
  return fake->async_supported;
}

/* A signalled eventfd stands in for a release fence: poll() reports POLLIN at
 * once, so the tests measure ownership and ordering rather than timing. */
static gint
fake_process_async (const GstMppRgaIm2dRequest * request,
    gint * release_fence_fd, gpointer user_data)
{
  FakeRga *fake = user_data;

  fake->process_async_calls++;
  errno = fake->process_errno;
  record_request (fake, request, TRUE);
  if (fake->async_im2d) {
    gint status;

    configured_core = configured_priority = G_MAXUINT64;
    rga_process_opt = fake_process_opt_async;
    status = gst_mpp_rga_real_process_async (request, release_fence_fd, NULL);
    rga_process_opt = fake_process_opt;
    check_submitted (request, IM_ASYNC);
    fake->last_request = *request;
    fail_unless (*release_fence_fd >= 0);
    fail_unless (fake->fences_handed_out < FAKE_RGA_MAX_FENCES);
    fake->fences[fake->fences_handed_out++] = *release_fence_fd;
    return status;
  }
  if (fake->missing_fence) {
    *release_fence_fd = -1;
    return fake->async_result;
  }
  fake->last_request = *request;
  *release_fence_fd = eventfd (fake->unsignalled ? 0 : 1,
      EFD_CLOEXEC | EFD_NONBLOCK);
  fail_unless (*release_fence_fd >= 0);
  if (fake->fence_at_zero) {
    fail_unless_equals_int (dup2 (*release_fence_fd, 0), 0);
    close (*release_fence_fd);
    *release_fence_fd = 0;
  }
  ledger_track (*release_fence_fd, "fence", FALSE);
  fail_unless (fake->fences_handed_out < FAKE_RGA_MAX_FENCES);
  fake->fences[fake->fences_handed_out++] = *release_fence_fd;
  if (fake->job_count == fake->flush_job)
    inject_flush_pair (fake->flush_target);
  if (fake->block_submit) {
    g_atomic_int_set (&fake->submit_entered, 1);
    while (!g_atomic_int_get (&fake->submit_release))
      g_usleep (1000);
  }
  return fake->async_result;
}

static void
fail_unless_fences_closed (const FakeRga * fake)
{
  guint i;

  for (i = 0; i < fake->fences_handed_out; i++)
    fail_unless (fcntl (fake->fences[i], F_GETFD) == -1 && errno == EBADF,
        "release fence %d (index %u) was leaked", fake->fences[i], i);
}

static const GstMppRgaBackendOps fake_ops = {
  .probe = fake_probe,
  .init = fake_init,
  .blit = fake_blit,
  .process = fake_process,
  .async_supported = fake_async_supported,
  .process_async = fake_process_async,
};

static TestConvert
test_convert_new (FakeRga * fake)
{
  TestConvert test;

  test.backend = gst_mpp_rga_backend_new (&fake_ops, fake);
  test.convert = g_object_new (GST_TYPE_RGA_CONVERT, NULL);
  rga_process_opt = fake_process_opt;
  gst_rga_convert_set_backend_for_test (test.convert, test.backend);
  return test;
}

static void
test_convert_clear (TestConvert * test)
{
  gst_object_unref (test->convert);
  gst_mpp_rga_backend_free (test->backend);
}

static GstCaps *
caps_from_string (const gchar * string)
{
  GstCaps *caps = gst_caps_from_string (string);

  fail_unless (caps != NULL);
  return caps;
}

static void
set_convert_caps (GstRgaConvert * convert, const gchar * input_string,
    const gchar * output_string)
{
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (convert);
  GstCaps *input = caps_from_string (input_string);
  GstCaps *output = caps_from_string (output_string);

  fail_unless (klass->set_caps (GST_BASE_TRANSFORM (convert), input, output));
  gst_caps_unref (input);
  gst_caps_unref (output);
}

static GstBuffer *
new_video_buffer (gboolean dmabuf, GstVideoFormat format, guint width,
    guint height, guint n_planes, const gsize * offsets, const gint * strides,
    gsize size)
{
  GstBuffer *buffer;

  if (dmabuf) {
    GstAllocator *allocator = gst_dmabuf_allocator_new ();
    GstMemory *memory;
    GError *error = NULL;
    gchar *name = NULL;
    gint fd = g_file_open_tmp ("rgaconvert-test-XXXXXX", &name, &error);

    fail_unless (fd >= 0, "%s", error ? error->message : "open failed");
    fail_unless_equals_int (ftruncate (fd, size), 0);
    g_unlink (name);
    g_clear_error (&error);
    g_free (name);
    memory = gst_dmabuf_allocator_alloc (allocator, fd, size);
    ledger_own (fd, "frame", memory);
    fail_unless (memory != NULL);
    buffer = gst_buffer_new ();
    gst_buffer_append_memory (buffer, memory);
    gst_object_unref (allocator);
  } else {
    buffer = gst_buffer_new_allocate (NULL, size, NULL);
  }

  fail_unless (gst_buffer_add_video_meta_full (buffer,
          GST_VIDEO_FRAME_FLAG_NONE, format, width, height, n_planes, offsets,
          strides) != NULL);
  return buffer;
}

static GstBuffer *
new_nv16_buffer (gboolean dmabuf, guint width, guint height, guint stride,
    guint hstride)
{
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, stride * hstride, };
  gint strides[GST_VIDEO_MAX_PLANES] = { stride, stride, };

  return new_video_buffer (dmabuf, GST_VIDEO_FORMAT_NV16, width, height, 2,
      offsets, strides, stride * hstride * 2);
}

static GstBuffer *
new_nv12_buffer (gboolean dmabuf, guint width, guint height, guint stride,
    guint hstride)
{
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, stride * hstride, };
  gint strides[GST_VIDEO_MAX_PLANES] = { stride, stride, };

  return new_video_buffer (dmabuf, GST_VIDEO_FORMAT_NV12, width, height, 2,
      offsets, strides, stride * hstride * 3 / 2);
}

typedef struct {
  GstDmaBufAllocator parent;
  gboolean refuse_tile;
  gint tile_pitch, tile_rows;
  guint refused_tiles;
  guint tiles;
  gint tile_fd;
  GstBaseTransform *flush_on_alloc;
  gsize refuse_size;
  guint allocations;
  gint allocated_fd[3];
  guint zero_fd_at;
  guint frees;
  gboolean unmappable;
  gsize allocated_size[8];
  /* Stops, restarts and flushes this element on the next allocation. */
  GstBaseTransform *restart_on_alloc;
} TestDmaAllocator;
typedef struct { GstDmaBufAllocatorClass parent; } TestDmaAllocatorClass;
G_DEFINE_TYPE (TestDmaAllocator, test_dma_allocator, GST_TYPE_DMABUF_ALLOCATOR);

static GstMemory *
test_dma_alloc (GstAllocator * allocator, gsize size, GstAllocationParams * params)
{
  TestDmaAllocator *test = (TestDmaAllocator *) allocator;
  gsize pixels = test->tile_pitch * test->tile_rows;
  gboolean tile = size == pixels * 3 / 2 || size == pixels * 4;
  gchar *name = NULL;
  gint fd;
  (void) params;
  if (test->flush_on_alloc) {
    inject_flush_pair (test->flush_on_alloc);
    test->flush_on_alloc = NULL;
  }
  if (test->restart_on_alloc) {
    GstBaseTransform *base = test->restart_on_alloc;

    test->restart_on_alloc = NULL;
    fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
    fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->start (base));
    inject_flush_pair (base);
  }
  if (size == test->refuse_size)
    return NULL;
  if (tile) {
    if (test->refuse_tile) {
      test->refused_tiles++;
      return NULL;
    }
    test->tiles++;
  }
  if (test->allocations < G_N_ELEMENTS (test->allocated_size))
    test->allocated_size[test->allocations] = size;
  if (test->unmappable) {
    /* A descriptor that cannot be mapped: CPU access to it fails. */
    fd = eventfd (0, EFD_CLOEXEC);
    fail_unless (fd >= 0);
    test->allocations++;
    ledger_track (fd, "scratch", TRUE);
    return gst_dmabuf_allocator_alloc (allocator, fd, size);
  }
  fd = g_file_open_tmp ("rga-pool-test-XXXXXX", &name, NULL);
  fail_unless (fd >= 0);
  if (test->zero_fd_at == test->allocations + 1 && fd != 0) {
    fail_unless_equals_int (dup2 (fd, 0), 0);
    close (fd);
    fd = 0;
  }
  if (tile)
    test->tile_fd = fd;
  if (test->allocations < G_N_ELEMENTS (test->allocated_fd))
    test->allocated_fd[test->allocations] = fd;
  test->allocations++;
  fail_unless_equals_int (ftruncate (fd, size), 0);
  if (tile) {
    /* Fresh sparse files are already zero. A short clear of the RGB or
     * full-range Y plane must not mistake that for a painted black tile. */
    const guint8 dirty[] = {0xa5, 0xa5, 0xa5, 0xa5};
    fail_unless_equals_int (pwrite (fd, dirty, 4, size - 4), 4);
    fail_unless_equals_int (pwrite (fd, dirty, 4, pixels - 4), 4);
  }
  g_unlink (name);
  g_free (name);
  ledger_track (fd, tile ? "tile" : "scratch", TRUE);
  return gst_dmabuf_allocator_alloc (allocator, fd, size);
}

static void
test_dma_free (GstAllocator * allocator, GstMemory * memory)
{
  ledger_disown (gst_fd_memory_get_fd (memory));
  ((TestDmaAllocator *) allocator)->frees++;
  GST_ALLOCATOR_CLASS (test_dma_allocator_parent_class)->free (allocator, memory);
}

static void
test_dma_allocator_class_init (TestDmaAllocatorClass * klass)
{
  GST_ALLOCATOR_CLASS (klass)->alloc = test_dma_alloc;
  GST_ALLOCATOR_CLASS (klass)->free = test_dma_free;
}

static void
test_dma_allocator_init (TestDmaAllocator * allocator)
{
  (void) allocator;
}

static GstCaps *
fixate_output (GstRgaConvert * convert, GstCaps * input, GstCaps * filter)
{
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (convert);
  GstCaps *output = klass->transform_caps (GST_BASE_TRANSFORM (convert),
      GST_PAD_SINK, input, filter);

  fail_unless (output != NULL);
  fail_if (gst_caps_is_empty (output));
  return klass->fixate_caps (GST_BASE_TRANSFORM (convert), GST_PAD_SINK,
      input, output);
}

static GstMessage *
pop_error (GstBus * bus)
{
  GstMessage *message = gst_bus_timed_pop_filtered (bus, GST_SECOND,
      GST_MESSAGE_ERROR);

  fail_unless (message != NULL);
  return message;
}

static void
clear_cpu_copy_env (void)
{
  g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
  g_unsetenv ("GST_MPP_RGA_HANDLE_CACHE");
  g_atomic_int_set (&fake_sync_status, 1);
  g_atomic_int_set (&fake_sync_errno, 0);
  g_atomic_int_set (&fake_sync_interrupts, 0);
  g_atomic_int_set (&fake_sync_queries, 0);
}

static TestDmaAllocator *
fit_allocator (TestConvert * test)
{
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);

  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test->convert, allocator);
  gst_object_unref (allocator);
  return (TestDmaAllocator *) allocator;
}

static void
check_job (const GstMppRgaIm2dRequest * job, gint x, gint y, gint w, gint h)
{
  gint sw = job->src_rect_width, sh = job->src_rect_height;
  gboolean turn = job->usage & (IM_HAL_TRANSFORM_ROT_90 | IM_HAL_TRANSFORM_ROT_270);
  gint dw = turn ? h : w, dh = turn ? w : h;

  fail_unless_equals_int (job->dst_x, x);
  fail_unless_equals_int (job->dst_y, y);
  fail_unless_equals_int (job->dst_rect_width, w);
  fail_unless_equals_int (job->dst_rect_height, h);
  fail_unless (sw >= 68 && sh >= 2 && w >= 68 && h >= 2);
  fail_unless (sw <= 8 * dw && dw <= 8 * sw && sh <= 8 * dh && dh <= 8 * sh);
  fail_if ((sw | sh | job->src_x | job->src_y | x | y | w | h |
          job->src_hstride | job->dst_hstride) & 1);
  fail_unless (job->src_x >= 0 && job->src_y >= 0 && x >= 0 && y >= 0);
  fail_unless (job->src_x + sw <= job->src_width &&
      job->src_y + sh <= job->src_height && x + w <= job->dst_width &&
      y + h <= job->dst_height);
  fail_unless (job->src_wstride >= job->src_width &&
      job->src_hstride >= job->src_height &&
      job->dst_wstride >= job->dst_width && job->dst_hstride >= job->dst_height);
  fail_unless_equals_int (job->src_wstride %
      (job->src_format == RK_FORMAT_BGRA_8888 ? 4 : 16), 0);
  fail_unless_equals_int (job->dst_wstride %
      (job->dst_format == RK_FORMAT_BGRA_8888 ? 4 : 16), 0);
  g_print ("JOB %dx%d -> (%d,%d,%d,%d) canvas %dx%d strides %d/%d usage %#x\n",
      sw, sh, x, y, w, h, job->dst_width, job->dst_height,
      job->src_wstride, job->dst_wstride, job->usage);
}

static void
expect_tile (TestDmaAllocator *alloc, gint width, gint height)
{
  alloc->tile_pitch = GST_ROUND_UP_16 (width);
  alloc->tile_rows = GST_ROUND_UP_16 (height);
}

static void
check_bar_source (const GstMppRgaIm2dRequest *bar, const TestDmaAllocator *alloc)
{
  guint8 pixel[4];
  const guint8 bgra[] = { 0, 0, 0, 255 };

  fail_unless (alloc->tiles > 0);
  fail_unless_equals_int (bar->src_fd, alloc->tile_fd);
  fail_unless (bar->src_fd != bar->dst_fd);
  fail_unless_equals_int (bar->src_handle, 0);
  fail_unless_equals_int (bar->src_format, bar->dst_format);
  fail_unless_equals_int (bar->src_x, 0);
  fail_unless_equals_int (bar->src_y, 0);
  fail_unless_equals_int (bar->src_wstride, alloc->tile_pitch);
  fail_unless_equals_int (bar->src_hstride, alloc->tile_rows);
  fail_unless_equals_int (bar->src_rect_width, bar->dst_rect_width);
  fail_unless_equals_int (bar->src_rect_height, bar->dst_rect_height);
  fail_unless_equals_int (bar->usage, 0);
  fail_unless_equals_int (bar->interp, IM_INTERP_DEFAULT);
  fail_unless_equals_int (bar->src_color_space_mode, IM_COLOR_SPACE_DEFAULT);
  fail_unless_equals_int (bar->dst_color_space_mode, IM_COLOR_SPACE_DEFAULT);
  fail_unless (gst_video_colorimetry_is_equal (&bar->colorspace_in,
          &bar->colorspace_out));
  fail_if (bar->csc_fallback);
  fail_unless_equals_int (pread (bar->src_fd, pixel, sizeof pixel, 0), 4);
  if (bar->src_format == RK_FORMAT_BGRA_8888) {
    fail_unless (memcmp (pixel, bgra, sizeof pixel) == 0);
  } else {
    fail_unless_equals_int (bar->src_format, RK_FORMAT_YCbCr_420_SP);
    fail_unless_equals_int (pixel[0],
        bar->colorspace_out.range == GST_VIDEO_COLOR_RANGE_0_255 ? 0 : 16);
    fail_unless_equals_int (pread (bar->src_fd, pixel, 2,
            alloc->tile_pitch * alloc->tile_rows), 2);
    fail_unless_equals_int (pixel[0], 128);
    fail_unless_equals_int (pixel[1], 128);
  }
}

GST_START_TEST (test_fit_rectangles_and_pixel_aspect_changes)
{
  const struct
  {
    gint width, height, p, q, crop_x, crop_w, rotation, canvas_w, canvas_h;
    gint x, y, w, h;
  } cases[] = {
    {1440, 1080, 1, 1, 0, 0, 0, 1920, 1080, 240, 0, 1440, 1080},
    {1440, 1080, 4, 3, 0, 0, 0, 1920, 1080, 0, 0, 1920, 1080},
    {1080, 1920, 1, 1, 0, 0, 0, 1920, 1080, 656, 0, 608, 1080},
    {1920, 1200, 1, 1, 0, 0, 0, 1920, 1080, 96, 0, 1728, 1080},
    {1920, 1080, 1, 1, 0, 0, 0, 852, 480, 0, 0, 852, 480},
    /* At full height 850 * 1701/1700 = 850.5. The 1.5 pixel gap fills
     * even though nearest-even alone would round down to 850. */
    {850, 480, 1701, 1700, 0, 0, 0, 852, 480, 0, 0, 852, 480},
    {850, 480, 851, 850, 0, 0, 0, 852, 480, 0, 0, 852, 480},
    /* Square pixels leave exactly 852 - 850 = 2, outside the strict rule.
     * x = 2 * floor(2/4) = 0, so both spare pixels go on the right. */
    {850, 480, 1, 1, 0, 0, 0, 852, 480, 0, 0, 850, 480},
    /* Full width keeps h = 1078. The gap is 1080 - 1078 = 2, so
     * y = 2 * floor(2/4) = 0, not 1. Both spare rows go below. */
    {1920, 1078, 1, 1, 0, 0, 0, 1920, 1080, 0, 0, 1920, 1078},
    {1920, 1080, 1, 1, 240, 1440, 0, 1920, 1080, 240, 0, 1440, 1080},
    {1920, 1080, 1, 1, 0, 0, 90, 1920, 1080, 656, 0, 608, 1080},
    {1440, 1080, 4, 3, 0, 0, 270, 1920, 1080, 656, 0, 608, 1080},
    {1918, 1080, 1, 1, 0, 0, 0, 1920, 1080, 0, 0, 1918, 1080},
    {1920, 1080, 1, 1, 0, 0, 0, 1080, 1920, 0, 656, 1080, 608},
    {4096, 4096, G_MAXINT, G_MAXINT - 1, 0, 0, 0, 4096, 4096, 0, 0, 4096, 4096},
  };
  const gchar *formats[] = { "NV12", "BGRA" };
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBus *bus = gst_bus_new ();
  TestDmaAllocator *allocator = fit_allocator (&test);
  FakeRga painting = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert painter = test_convert_new (&painting);
  TestDmaAllocator *paint_alloc = fit_allocator (&painter);
  guint i, j;

  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (base, "fit", TRUE, NULL);
  allocator->refuse_tile = TRUE;
  g_object_set (painter.convert, "fit", TRUE, "interpolation", IM_INTERP_LINEAR,
      NULL);
  for (j = 0; j < G_N_ELEMENTS (formats); j++) {
    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
      const gint cw = cases[i].canvas_w, ch = cases[i].canvas_h;
      gint width = cases[i].width, height = cases[i].height;
      g_autofree gchar *src = g_strdup_printf ("video/x-raw(memory:DMABuf),"
          "format=NV12,width=%d,height=%d,pixel-aspect-ratio=%d/%d",
          width, height, cases[i].p, cases[i].q);
      g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
          "format=%s,width=%d,height=%d,pixel-aspect-ratio=1/1",
          formats[j], cw, ch);
      gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, };
      gint strides[GST_VIDEO_MAX_PLANES] = { GST_ROUND_UP_4 (cw) * 4, };
      GstBuffer *input = new_nv12_buffer (TRUE, width, height,
          GST_ROUND_UP_16 (width), height);
      GstBuffer *output = j ? new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA,
          cw, ch, 1, offsets, strides, strides[0] * ch) :
          new_nv12_buffer (TRUE, cw, ch, GST_ROUND_UP_16 (cw), ch);
      guint before = fake.process_calls;
      gint x, y, w, h;
      GstFlowReturn flow;

      gint right = cw - cases[i].w - cases[i].x;
      gint bottom = ch - cases[i].h - cases[i].y;
      if (right && cases[i].x < 68)
        expect_tile (allocator, ch, right);
      else
        expect_tile (allocator, right ? right : cw, right ? ch : bottom);
      expect_tile (paint_alloc, allocator->tile_pitch, allocator->tile_rows);
      set_convert_caps (test.convert, src, dst);
      /* The first two frames differ only in the input pixel aspect. */
      if (i != 1)
        g_object_set (base, "crop-x", cases[i].crop_x, "crop-w",
            cases[i].crop_w, "rotation", cases[i].rotation, NULL);
      /* A missing black source must still fail closed with the exact
       * computed geometry. Then exercise the same frame with a real tile. */
      flow = klass->transform (base, input, output);
      if (cases[i].w == cw && cases[i].h == ch) {
        fail_unless_equals_int (flow, GST_FLOW_OK);
        fail_unless_equals_int (fake.process_calls, before + 1);
        x = fake.last_request.dst_x;
        y = fake.last_request.dst_y;
        w = fake.last_request.dst_rect_width;
        h = fake.last_request.dst_rect_height;
      } else {
        const GstStructure *details;
        GstMessage *message;

        fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
        fail_unless_equals_int (fake.process_calls, before);
        message = pop_error (bus);
        gst_message_parse_error_details (message, &details);
        fail_unless (details && gst_structure_get (details,
                "x", G_TYPE_INT, &x, "y", G_TYPE_INT, &y,
                "width", G_TYPE_INT, &w, "height", G_TYPE_INT, &h, NULL));
        gst_message_unref (message);
      }
      fail_unless_equals_int (x, cases[i].x);
      fail_unless_equals_int (y, cases[i].y);
      fail_unless_equals_int (w, cases[i].w);
      fail_unless_equals_int (h, cases[i].h);
      set_convert_caps (painter.convert, src, dst);
      if (i != 1)
        g_object_set (painter.convert, "crop-x", cases[i].crop_x, "crop-w",
            cases[i].crop_w, "rotation", cases[i].rotation, NULL);
      painting.job_count = 0;
      before = painting.process_calls;
      fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (
                  painter.convert), input, output), GST_FLOW_OK);
      /* Check each exposed edge, including both 656-row horizontal bars
       * for a wide camera on a portrait canvas and single spare pairs. */
      for (guint edge = 0; edge < (guint) ((x != 0) + (w != cw) +
              (y != 0) + (h != ch)); edge++) {
        check_bar_source (&painting.jobs[edge], paint_alloc);
        fail_unless (painting.jobs[edge].src_fd !=
            gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (input, 0)));
      }
      if (w != cw && x < 68) {
        fail_unless_equals_int (painting.process_calls, before + 3);
        check_job (&painting.jobs[0], 0, w, ch, 2);
        check_job (&painting.jobs[1], 0, 0, ch, w);
        check_job (&painting.jobs[2], 0, 0, cw, ch);
        fail_unless_equals_int (painting.jobs[0].src_rect_height, 2);
        fail_unless_equals_int (painting.jobs[2].interp, IM_INTERP_DEFAULT);
        fail_unless_equals_int (painting.jobs[2].dst_color_space_mode,
            IM_COLOR_SPACE_DEFAULT);
        fail_unless (gst_video_colorimetry_is_equal (
                &painting.jobs[2].colorspace_in, &painting.jobs[2].colorspace_out));
      } else {
        guint n = 0;

        if (x)
          check_job (&painting.jobs[n++], 0, 0, x, ch);
        if (w != cw)
          check_job (&painting.jobs[n++], x + w, 0, cw - w - x, ch);
        if (y)
          check_job (&painting.jobs[n++], 0, 0, cw, y);
        if (h != ch)
          check_job (&painting.jobs[n++], 0, y + h, cw, ch - h - y);
        check_job (&painting.jobs[n++], x, y, w, h);
        fail_unless_equals_int (painting.process_calls, before + n);
      }
      g_print ("FIT %s %dx%d PAR %d/%d crop %d:%d rotation %d -> %dx%d "
          "rect (%d,%d,%d,%d) requests=%u\n", formats[j], width, height,
          cases[i].p, cases[i].q, cases[i].crop_x, cases[i].crop_w,
          cases[i].rotation, cw, ch, x, y, w, h, painting.process_calls - before);
      gst_buffer_unref (input);
      gst_buffer_unref (output);
    }
  }
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  gst_object_unref (bus);
  test_convert_clear (&painter);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_full_frame_matches_default_request)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv12_buffer (TRUE, 1280, 720, 1280, 720);
  GstBuffer *output = new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
  GstMppRgaIm2dRequest original;
  GParamSpec *spec = g_object_class_find_property (G_OBJECT_GET_CLASS (base),
      "fit");
  gboolean fit;

  fail_unless (spec && (spec->flags & GST_PARAM_MUTABLE_READY));
  g_object_get (base, "fit", &fit, NULL);
  fail_if (fit);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=1280,height=720",
      "video/x-raw(memory:DMABuf),format=NV12,width=1920,height=1080");
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  original = fake.last_request;
  fail_unless_equals_int (gst_element_set_state (GST_ELEMENT (base),
          GST_STATE_READY), GST_STATE_CHANGE_SUCCESS);
  g_object_set (base, "fit", TRUE, NULL);
  g_object_get (base, "fit", &fit, NULL);
  fail_unless (fit);
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 2);
  fail_unless (memcmp (&original, &fake.last_request, sizeof original) == 0);
  fail_unless_equals_int (gst_element_set_state (GST_ELEMENT (base),
          GST_STATE_PAUSED), GST_STATE_CHANGE_SUCCESS);
  g_object_set (base, "fit", FALSE, NULL);
  g_object_get (base, "fit", &fit, NULL);
  fail_unless (fit);
  gst_element_set_state (GST_ELEMENT (base), GST_STATE_NULL);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_colorimetry_identity)
{
  const struct { const gchar *format, *color; } cases[] = {
#if GST_CHECK_VERSION(1, 24, 0)
    {"DMA_DRM,drm-format=NV12", "bt709"},
    {"DMA_DRM,drm-format=AR24", "sRGB"},
#endif
    {"NV12", "bt709"},
    {"BGRA", "sRGB"},
  };
  const GstPadDirection directions[] = { GST_PAD_SINK, GST_PAD_SRC };
  FakeRga fake = {.available = TRUE };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  guint i, j;

  g_object_set (base, "fit", TRUE, NULL);
  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    g_autofree gchar *text = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=%s,width=1440,height=1080,framerate=30/1", cases[i].format);
    g_autoptr (GstCaps) plain = caps_from_string (text);

    for (j = 0; j < G_N_ELEMENTS (directions); j++) {
      GstPadDirection direction = directions[j];
      g_autoptr (GstCaps) caps = gst_caps_copy (plain);
      g_autoptr (GstCaps) offers = NULL;
      guint k;

      gst_caps_set_simple (caps, "colorimetry", G_TYPE_STRING, cases[i].color,
          "pixel-aspect-ratio", GST_TYPE_FRACTION, j ? 1 : 4, j ? 1 : 3, NULL);
      offers = klass->transform_caps (base, direction, caps, NULL);
      fail_if (gst_caps_is_empty (offers));
      /* Check the preferred offer, its fixation, and fixation when the
       * peer supplies the same format but omits colorimetry. */
      for (k = 0; k < 3; k++) {
        g_autoptr (GstCaps) result = k ? klass->fixate_caps (base, direction,
            caps, gst_caps_copy (k == 1 ? offers : plain)) :
            gst_caps_copy_nth (offers, 0);
        const GstStructure *s = gst_caps_get_structure (result, 0);
        const gchar *color = gst_structure_get_string (s, "colorimetry");
        gint n, d;

        fail_unless (g_strcmp0 (color, cases[i].color) == 0,
            "%s %s %s lost %s", cases[i].format, j ? "reverse" : "forward",
            k ? "fixation" : "identity", cases[i].color);
        fail_unless (gst_caps_can_intersect (result, plain));
        fail_unless (gst_structure_get_fraction (s, "framerate", &n, &d));
        fail_unless_equals_int (n, 30);
        fail_unless_equals_int (d, 1);
        if (direction == GST_PAD_SINK) {
          fail_unless (gst_structure_get_fraction (s, "pixel-aspect-ratio",
                  &n, &d));
          fail_unless_equals_int (n, 1);
          fail_unless_equals_int (d, 1);
        } else {
          fail_if (gst_structure_has_field (s, "pixel-aspect-ratio"));
        }
      }
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_caps_both_directions)
{
  FakeRga fake = {.available = TRUE };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstCaps *src = caps_from_string ("video/x-raw(memory:DMABuf),format=NV16,"
      "width=1440,height=1080,pixel-aspect-ratio=4/3,colorimetry=bt709,"
      "framerate=30/1");
  GstCaps *offers, *fixed;
  const struct { const gchar *fields; gboolean allowed; } cases[] = {
    {"format=NV12,pixel-aspect-ratio=1/1", TRUE},
    {"format=BGRA", TRUE},
    {"format=NV16", FALSE},
    {"format=NV12,pixel-aspect-ratio=4/3", FALSE},
    {"format=BGRA,width=853", FALSE},
    {"format=NV12,height=66", FALSE},
    {"format=NV12,width=4098", FALSE},
#if GST_CHECK_VERSION(1, 24, 0)
    {"format=DMA_DRM,drm-format=NV12", TRUE},
    {"format=DMA_DRM,drm-format=AR24", TRUE},
    {"format=DMA_DRM,drm-format=AB24", FALSE},
    {"format=DMA_DRM,drm-format=NV12:0x0100000000000001", FALSE},
#endif
  };
  guint i;

  g_object_set (base, "fit", TRUE, NULL);
  offers = klass->transform_caps (base, GST_PAD_SINK, src, NULL);
  for (i = 0; i < gst_caps_get_size (offers); i++) {
    GstStructure *s = gst_caps_get_structure (offers, i);
    gint n, d;

    fail_unless (gst_structure_get_fraction (s, "pixel-aspect-ratio", &n, &d));
    fail_unless_equals_int (n, 1);
    fail_unless_equals_int (d, 1);
    fail_unless (gst_structure_get_fraction (s, "framerate", &n, &d));
    fail_unless_equals_int (n, 30);
    fail_unless_equals_int (d, 1);
  }
  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    g_autofree gchar *text = g_strconcat ("video/x-raw(memory:DMABuf),",
        cases[i].fields, ",framerate=30/1", NULL);
    GstCaps *dst = caps_from_string (text);
    GstCaps *reverse = klass->transform_caps (base, GST_PAD_SRC, dst, NULL);

    fail_unless_equals_int (gst_caps_can_intersect (offers, dst),
        cases[i].allowed);
    fail_unless_equals_int (gst_caps_is_empty (reverse), !cases[i].allowed);
    if (cases[i].allowed) {
      GstCaps *negotiated = fixate_output (test.convert, src, dst);

      fail_unless (gst_caps_can_intersect (reverse, src));
      fail_unless (klass->set_caps (base, src, negotiated));
      gst_caps_unref (negotiated);
    }
    gst_caps_unref (reverse);
    gst_caps_unref (dst);
  }
  gst_caps_unref (offers);
  fixed = fixate_output (test.convert, src, NULL);
  fail_unless (gst_caps_features_contains (gst_caps_get_features (fixed, 0),
          GST_CAPS_FEATURE_MEMORY_DMABUF));
  fail_unless_equals_string (gst_structure_get_string (
          gst_caps_get_structure (fixed, 0), "colorimetry"), "bt709");
  fail_unless (klass->set_caps (base, src, fixed));
  gst_caps_unref (fixed);
  /* Exercise a PAR-only CAPS event through the running element, not just
   * the set_caps vfunc. A rejected second frame must never reach the peer. */
  {
    GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
    GstHarness *h;

    gst_object_ref_sink (test.convert);
    gst_object_ref_sink (allocator);
    gst_rga_convert_set_allocator_for_test (test.convert, allocator);
    fake.process_result = IM_STATUS_SUCCESS;
    h = gst_harness_new_with_element (GST_ELEMENT (base), "sink", "src");
    gst_harness_set_propose_allocator (h, allocator, NULL);
    gst_harness_set_caps_str (h,
        "video/x-raw(memory:DMABuf),format=NV16,width=1440,height=1080,"
        "pixel-aspect-ratio=4/3,framerate=30/1",
        "video/x-raw(memory:DMABuf),format=NV12,width=1920,height=1080,"
        "pixel-aspect-ratio=1/1,framerate=30/1");
    fail_unless_equals_int (gst_harness_push (h,
            new_nv16_buffer (TRUE, 1440, 1080, 1440, 1080)), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    gst_buffer_unref (gst_harness_pull (h));
    gst_harness_set_src_caps_str (h,
        "video/x-raw(memory:DMABuf),format=NV16,width=1440,height=1080,"
        "pixel-aspect-ratio=1/1,framerate=30/1");
    expect_tile ((TestDmaAllocator *) allocator, 240, 1080);
    ((TestDmaAllocator *) allocator)->refuse_tile = TRUE;
    fail_unless_equals_int (gst_harness_push (h,
            new_nv16_buffer (TRUE, 1440, 1080, 1440, 1080)),
        GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    fail_unless_equals_int (fake.process_calls, 1);
    ((TestDmaAllocator *) allocator)->refuse_tile = FALSE;
    fail_unless_equals_int (gst_harness_push (h,
            new_nv16_buffer (TRUE, 1440, 1080, 1440, 1080)), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    fail_unless_equals_int (fake.process_calls, 4);
    check_job (&fake.last_request, 240, 0, 1440, 1080);
    gst_buffer_unref (gst_harness_pull (h));
    gst_harness_teardown (h);
  }
  gst_caps_unref (src);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_refuses_invalid_geometry)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstCaps *src = caps_from_string ("video/x-raw,format=NV12,width=68,height=68");
  GstCaps *dst = gst_caps_copy (src);
  GstBuffer *input = new_nv12_buffer (TRUE, 68, 68, 68, 68);
  GstBuffer *output = new_nv12_buffer (TRUE, 68, 68, 68, 68);
  gint p;

  g_object_set (base, "fit", TRUE, NULL);
  for (p = -1; p <= 0; p++) {
    gst_caps_set_simple (src, "pixel-aspect-ratio", GST_TYPE_FRACTION, p, 1,
        NULL);
    fail_if (klass->set_caps (base, src, dst));
  }
  gst_caps_set_simple (src, "pixel-aspect-ratio", G_TYPE_STRING,
      "2147483648/1", NULL);
  fail_if (klass->set_caps (base, src, dst));
  gst_caps_set_simple (src, "pixel-aspect-ratio", GST_TYPE_FRACTION,
      G_MAXINT, 1, NULL);
  fail_unless (klass->set_caps (base, src, dst));
  fail_unless_equals_int (klass->transform (base, input, output),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless (klass->set_caps (base, dst, dst));
  g_object_set (base, "crop-x", 68, NULL);
  fail_unless_equals_int (klass->transform (base, input, output),
      GST_FLOW_NOT_NEGOTIATED);
  gst_caps_set_simple (src, "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
      "format", G_TYPE_STRING, "BGRA", "width", G_TYPE_INT, 69, NULL);
  fail_if (klass->set_caps (base, dst, src));
  gst_buffer_unref (input);
  gst_buffer_unref (output);

  /* width * PAR numerator * canvas height exceeds UINT64_MAX. The ideal
   * height rounds to zero; wrapping would instead produce a near square. */
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=2097154,height=2,"
      "pixel-aspect-ratio=2147483647/2147483646",
      "video/x-raw,format=NV12,width=4096,height=4096");
  g_object_set (base, "crop-x", 0, NULL);
  input = new_nv12_buffer (TRUE, 2097154, 2, 2097154, 2);
  output = new_nv12_buffer (TRUE, 4096, 4096, 4096, 4096);
  fail_unless_equals_int (klass->transform (base, input, output),
      GST_FLOW_NOT_NEGOTIATED);
  {
    guint64 rejected;
    g_object_get (base, "layout-rejections", &rejected, NULL);
    fail_unless_equals_uint64 (rejected, 3);
  }
  fail_unless_equals_int (fake.process_calls, 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  gst_caps_unref (src);
  gst_caps_unref (dst);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_caps_and_property_contract)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstElementClass *klass = GST_ELEMENT_GET_CLASS (test.convert);
  GstPadTemplate *sink = gst_element_class_get_pad_template (klass, "sink");
  GstCaps *caps = gst_pad_template_get_caps (sink);
  gchar *caps_string = gst_caps_to_string (caps);
  const gchar *formats[] = {
    "NV12", "NV16", "NV21", "NV61", "I420", "YUY2", "UYVY", "BGR",
    "RGB", "BGRA", "RGBA", "RGB16",
  };
  const gchar *properties[] = {
    "rotation", "hflip", "vflip", "core-mask", "priority", "crop-x",
    "crop-y", "crop-w", "crop-h", "conversion-fallback-frames",
    "conversion-dropped-frames", "layout-rejections",
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (formats); i++)
    fail_unless (g_strstr_len (caps_string, -1, formats[i]) != NULL);
  fail_unless (g_strstr_len (caps_string, -1, "memory:DMABuf") != NULL);
  fail_unless (g_strstr_len (caps_string, -1, "P010") == NULL);
  fail_unless (g_strstr_len (caps_string, -1, "NV15") == NULL);
  for (i = 0; i < G_N_ELEMENTS (properties); i++)
    fail_unless (g_object_class_find_property (G_OBJECT_GET_CLASS
            (test.convert), properties[i]) != NULL);

  g_free (caps_string);
  gst_caps_unref (caps);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_rotation_and_crop_fixate_natural_output_dimensions)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=1920,height=1080,framerate=60/1,interlace-mode=progressive");
  GstCaps *output;
  GstStructure *structure;
  gint width;
  gint height;

  g_object_set (test.convert, "rotation", GST_RGA_ROTATION_90, "crop-x", 16,
      "crop-y", 8, "crop-w", 1280, "crop-h", 720, NULL);
  output = fixate_output (test.convert, input, NULL);
  structure = gst_caps_get_structure (output, 0);
  fail_unless (gst_structure_get_int (structure, "width", &width));
  fail_unless (gst_structure_get_int (structure, "height", &height));
  fail_unless_equals_int (width, 720);
  fail_unless_equals_int (height, 1280);

  gst_caps_unref (output);
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_caps_negotiation_matrix)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  const struct
  {
    const gchar *input;
    const gchar *output;
    GstRgaRotation rotation;
  } cases[] = {
    {"video/x-raw(memory:DMABuf),format=NV16,width=1920,height=1080,framerate=60/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=NV12,width=720,height=1280,framerate=60/1,interlace-mode=progressive",
        GST_RGA_ROTATION_90},
    {"video/x-raw(memory:DMABuf),format=BGR,width=3840,height=2160,framerate=60/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=RGBA,width=1920,height=1080,framerate=60/1,interlace-mode=progressive",
        GST_RGA_ROTATION_0},
    {"video/x-raw,format=I420,width=1280,height=720,framerate=30/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=RGB16,width=640,height=360,framerate=30/1,interlace-mode=progressive",
        GST_RGA_ROTATION_180},
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstCaps *input = caps_from_string (cases[i].input);
    GstCaps *filter = caps_from_string (cases[i].output);
    GstCaps *output;

    g_object_set (test.convert, "rotation", cases[i].rotation, NULL);
    output = fixate_output (test.convert, input, filter);
    fail_unless (gst_caps_is_subset (output, filter));
    gst_caps_unref (output);
    gst_caps_unref (filter);
    gst_caps_unref (input);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fixation_preserves_omitted_yuv_colorimetry)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=3840,height=2160,colorimetry=2:4:7:1");
  GstCaps *output = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=3840,height=2160");
  const gchar *color;

  output = klass->fixate_caps (GST_BASE_TRANSFORM (test.convert), GST_PAD_SINK,
      input, output);
  color = gst_structure_get_string (gst_caps_get_structure (output, 0),
      "colorimetry");
  fail_unless (color != NULL, "NV16 to NV12 fixation dropped input colorimetry");
  fail_unless_equals_string (color, "2:4:7:1");
  gst_caps_unref (output);
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_transform_caps_prefers_identity_colorimetry_both_directions)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=3840,height=2160,colorimetry=2:4:7:1");
  const GstPadDirection directions[] = { GST_PAD_SINK, GST_PAD_SRC };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (directions); i++) {
    GstCaps *output = klass->transform_caps (GST_BASE_TRANSFORM (test.convert),
        directions[i], input, NULL);
    const gchar *color = gst_structure_get_string
        (gst_caps_get_structure (output, 0), "colorimetry");

    fail_unless (color != NULL, "transform_caps lost identity colorimetry");
    fail_unless_equals_string (color, "2:4:7:1");
    gst_caps_unref (output);
  }
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fixation_does_not_relabel_explicit_bt709_or_rgb)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=3840,height=2160,colorimetry=2:4:7:1");
  GstCaps *filter = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=3840,height=2160,colorimetry=bt709");
  GstCaps *output = fixate_output (test.convert, input, filter);

  fail_unless_equals_string (gst_structure_get_string
      (gst_caps_get_structure (output, 0), "colorimetry"), "bt709");
  gst_caps_unref (output);
  gst_caps_unref (filter);
  filter = caps_from_string
      ("video/x-raw(memory:DMABuf),format=BGR,width=3840,height=2160");
  output = fixate_output (test.convert, input, filter);
  fail_if (gst_structure_has_field (gst_caps_get_structure (output, 0),
      "colorimetry"), "YUV matrix must not be copied into RGB caps");
  gst_caps_unref (output);
  gst_caps_unref (filter);
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_one_process_call_honors_stride_crop_and_transform)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstBuffer *input;
  GstBuffer *output;
  GstFlowReturn flow;
  guint64 fallback = G_MAXUINT64;
  guint64 dropped = G_MAXUINT64;
  guint64 rejected = G_MAXUINT64;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  g_object_set (test.convert, "rotation", GST_RGA_ROTATION_90, "hflip", TRUE,
      "core-mask", GST_RGA_CORE_RGA3_CORE0 | GST_RGA_CORE_RGA3_CORE1,
      "priority", 4, "crop-x", 16, "crop-y", 8, "crop-w", 600,
      "crop-h", 440, NULL);
  input = new_nv16_buffer (TRUE, 640, 480, 672, 496);
  output = new_nv12_buffer (TRUE, 320, 240, 352, 256);
  flow = klass->transform (GST_BASE_TRANSFORM (test.convert), input, output);

  fail_unless_equals_int (flow, GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  fail_unless_equals_int (fake.last_request.src_width, 640);
  fail_unless_equals_int (fake.last_request.src_height, 480);
  fail_unless_equals_int (fake.last_request.src_wstride, 672);
  fail_unless_equals_int (fake.last_request.src_hstride, 496);
  fail_unless_equals_int (fake.last_request.dst_wstride, 352);
  fail_unless_equals_int (fake.last_request.dst_hstride, 256);
  fail_unless_equals_int (fake.last_request.src_x, 16);
  fail_unless_equals_int (fake.last_request.src_y, 8);
  fail_unless_equals_int (fake.last_request.src_rect_width, 600);
  fail_unless_equals_int (fake.last_request.src_rect_height, 440);
  fail_unless_equals_int (fake.last_request.dst_rect_width, 320);
  fail_unless_equals_int (fake.last_request.dst_rect_height, 240);
  fail_unless ((fake.last_request.usage & IM_HAL_TRANSFORM_ROT_90) != 0);
  fail_unless ((fake.last_request.usage & IM_HAL_TRANSFORM_FLIP_H) != 0);
  fail_unless_equals_int (fake.last_request.core_mask,
      GST_RGA_CORE_RGA3_CORE0 | GST_RGA_CORE_RGA3_CORE1);
  fail_unless_equals_int (fake.last_request.priority, 4);
  fail_unless (gst_buffer_get_video_meta (output) != NULL);
  g_object_get (test.convert, "conversion-fallback-frames", &fallback,
      "conversion-dropped-frames", &dropped, "layout-rejections", &rejected,
      NULL);
  fail_unless_equals_uint64 (fallback, 0);
  fail_unless_equals_uint64 (dropped, 0);
  fail_unless_equals_uint64 (rejected, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_system_memory_input_is_typed_refusal)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstBus *bus = gst_element_get_bus (pipeline);
  GstBuffer *input;
  GstBuffer *output;
  GstMessage *message;
  GError *error = NULL;
  gchar *debug = NULL;
  guint64 fallback = G_MAXUINT64;
  guint64 dropped = 0;

  gst_bin_add (GST_BIN (pipeline), GST_ELEMENT (test.convert));
  set_convert_caps (test.convert,
      "video/x-raw,format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (FALSE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  message = pop_error (bus);
  gst_message_parse_error (message, &error, &debug);
  fail_unless_equals_int (error->domain, GST_CORE_ERROR);
  fail_unless_equals_int (error->code, GST_CORE_ERROR_NEGOTIATION);
  fail_unless (g_strstr_len (error->message, -1, "system-memory input") !=
      NULL);
  g_object_get (test.convert, "conversion-fallback-frames", &fallback,
      "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (fallback, 0);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_int (fake.process_calls, 0);

  g_clear_error (&error);
  g_free (debug);
  gst_message_unref (message);
  gst_buffer_unref (output);
  gst_buffer_unref (input);
  gst_object_unref (bus);
  gst_object_unref (pipeline);
  gst_mpp_rga_backend_free (test.backend);
}
GST_END_TEST;

GST_START_TEST (test_invalid_stride_layout_updates_rejection_counters)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, 640 * 480 + 1, };
  gint strides[GST_VIDEO_MAX_PLANES] = { 640, 640, };
  GstBuffer *input;
  GstBuffer *output;
  guint64 dropped = 0;
  guint64 rejected = 0;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_video_buffer (TRUE, GST_VIDEO_FORMAT_NV16, 640, 480, 2,
      offsets, strides, 640 * 480 * 2 + 1);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped,
      "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_uint64 (rejected, 1);
  fail_unless_equals_int (fake.process_calls, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_backend_failure_updates_drop_counter)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_NOT_SUPPORTED };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstBuffer *input;
  GstBuffer *output;
  guint64 dropped = 0;
  guint64 rejected = G_MAXUINT64;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped,
      "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_uint64 (rejected, 0);
  fail_unless_equals_int (fake.process_calls, 1);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_unavailable_backend_fails_ready_with_typed_error)
{
  FakeRga fake = {.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstBus *bus = gst_element_get_bus (pipeline);
  GstMessage *message;
  GError *error = NULL;
  gchar *debug = NULL;

  gst_bin_add (GST_BIN (pipeline), GST_ELEMENT (test.convert));
  fail_unless_equals_int (gst_element_set_state (pipeline, GST_STATE_READY),
      GST_STATE_CHANGE_FAILURE);
  message = pop_error (bus);
  gst_message_parse_error (message, &error, &debug);
  fail_unless_equals_int (error->domain, GST_RESOURCE_ERROR);
  fail_unless_equals_int (error->code, GST_RESOURCE_ERROR_NOT_FOUND);
  fail_unless (g_strstr_len (error->message, -1, "trial-verified RGA backend")
      != NULL);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  g_clear_error (&error);
  g_free (debug);
  gst_message_unref (message);
  gst_object_unref (bus);
  gst_object_unref (pipeline);
  gst_mpp_rga_backend_free (test.backend);
}
GST_END_TEST;

GST_START_TEST (test_allocation_offers_and_accepts_dmabuf_pool)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstAllocator *allocator = gst_dmabuf_allocator_new ();
  GstCaps *input_caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=BGR,width=1919,height=1079,framerate=60/1,interlace-mode=progressive");
  GstCaps *output_caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=1280,height=720,framerate=60/1,interlace-mode=progressive");
  GstQuery *propose = gst_query_new_allocation (input_caps, TRUE);
  GstQuery *decide = gst_query_new_allocation (output_caps, TRUE);
  GstBufferPool *downstream_pool = gst_video_buffer_pool_new ();
  GstStructure *config;
  GstBufferPool *pool;
  GstAllocator *pool_allocator = NULL;
  GstAllocationParams params;
  guint size;
  guint min;
  guint max;

  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  fail_unless (klass->propose_allocation (GST_BASE_TRANSFORM (test.convert),
          NULL, propose));
  fail_unless (gst_query_get_n_allocation_pools (propose) > 0);
  gst_query_parse_nth_allocation_pool (propose, 0, &pool, &size, &min, &max);
  fail_unless (pool != NULL);
  config = gst_buffer_pool_get_config (pool);
  fail_unless (gst_buffer_pool_config_has_option (config,
          GST_BUFFER_POOL_OPTION_VIDEO_META));
  fail_unless (gst_buffer_pool_config_has_option (config,
          GST_BUFFER_POOL_OPTION_VIDEO_ALIGNMENT));
  gst_buffer_pool_config_get_allocator (config, &pool_allocator, &params);
  fail_unless (pool_allocator == allocator);
  fail_unless (size > 1919 * 1079 * 3);
  gst_structure_free (config);
  gst_object_unref (pool);

  config = gst_buffer_pool_get_config (downstream_pool);
  gst_buffer_pool_config_set_params (config, output_caps, 1280 * 720 * 3 / 2,
      2, 0);
  gst_buffer_pool_config_set_allocator (config, allocator, NULL);
  gst_buffer_pool_config_add_option (config, GST_BUFFER_POOL_OPTION_VIDEO_META);
  fail_unless (gst_buffer_pool_set_config (downstream_pool, config));
  gst_query_add_allocation_pool (decide, downstream_pool,
      1280 * 720 * 3 / 2, 2, 0);
  fail_unless (klass->decide_allocation (GST_BASE_TRANSFORM (test.convert),
          decide));
  gst_query_parse_nth_allocation_pool (decide, 0, &pool, &size, &min, &max);
  fail_unless (pool == downstream_pool);
  config = gst_buffer_pool_get_config (pool);
  gst_buffer_pool_config_get_allocator (config, &pool_allocator, &params);
  fail_unless (pool_allocator == allocator);
  gst_structure_free (config);

  gst_object_unref (pool);
  gst_object_unref (downstream_pool);
  gst_query_unref (decide);
  gst_query_unref (propose);
  gst_caps_unref (output_caps);
  gst_caps_unref (input_caps);
  gst_object_unref (allocator);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_allocation_query_pool_references_are_released)
{
  guint variant;

  for (variant = 0; variant < 4; variant++) {
    FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
    TestConvert test = test_convert_new (&fake);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
    GstAllocator *allocator = gst_dmabuf_allocator_new ();
    GstCaps *caps = caps_from_string
        ("video/x-raw(memory:DMABuf),format=NV12,width=1280,height=720,framerate=30/1,interlace-mode=progressive");
    GstQuery *query = gst_query_new_allocation (caps, TRUE);
    GWeakRef weak[2];
    guint count;
    guint i;

    gst_rga_convert_set_allocator_for_test (test.convert, allocator);
    if (variant == 1 || variant == 3) {
      GstBufferPool *first = variant == 1 ? gst_video_buffer_pool_new () : NULL;

      gst_query_add_allocation_pool (query, first, 1280 * 720 * 3 / 2, 2, 0);
      gst_clear_object (&first);
    }
    if (variant != 2) {
      GstBufferPool *pool = gst_video_buffer_pool_new ();
      GstStructure *config = gst_buffer_pool_get_config (pool);

      gst_buffer_pool_config_set_params (config, caps, 1280 * 720 * 3 / 2, 2, 0);
      gst_buffer_pool_config_set_allocator (config, allocator, NULL);
      fail_unless (gst_buffer_pool_set_config (pool, config));
      gst_query_add_allocation_pool (query, pool, 1280 * 720 * 3 / 2, 2, 0);
      gst_object_unref (pool);
    }

    fail_unless (klass->decide_allocation (GST_BASE_TRANSFORM (test.convert),
            query));
    count = gst_query_get_n_allocation_pools (query);
    fail_unless (count > 0 && count <= G_N_ELEMENTS (weak));
    for (i = 0; i < count; i++) {
      GstBufferPool *pool;
      gpointer alive;

      gst_query_parse_nth_allocation_pool (query, i, &pool, NULL, NULL, NULL);
      g_weak_ref_init (&weak[i], pool);
      alive = g_weak_ref_get (&weak[i]);
      fail_unless (i != 0 || alive != NULL);
      gst_clear_object (&alive);
      gst_clear_object (&pool);
    }
    gst_query_unref (query);
    gst_caps_unref (caps);
    gst_object_unref (allocator);
    test_convert_clear (&test);
    for (i = 0; i < count; i++) {
      gpointer retained = g_weak_ref_get (&weak[i]);

      fail_unless (retained == NULL,
          "variant %u pool %u retained after query and converter teardown",
          variant, i);
      g_weak_ref_clear (&weak[i]);
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_colorimetry_reaches_improcess)
{
  const struct
  {
    const gchar *color;
    gint y2r;
    gint r2y;
  } cases[] = {
    {"bt601", IM_YUV_TO_RGB_BT601_LIMIT, IM_RGB_TO_YUV_BT601_LIMIT},
    {"bt709", IM_YUV_TO_RGB_BT709_LIMIT, IM_RGB_TO_YUV_BT709_LIMIT},
    {"1:4:16:4", IM_YUV_TO_RGB_BT601_FULL, IM_RGB_TO_YUV_BT601_FULL},
    {"1:3:5:1", 0, 0},
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint i;
  guint direction;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    for (direction = 0; direction < 2; direction++) {
      gchar *yuv_caps = g_strdup_printf (
          "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,colorimetry=%s",
          cases[i].color);
      const gchar *rgb_caps =
          "video/x-raw(memory:DMABuf),format=BGR,width=640,height=480,colorimetry=sRGB";
      gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, };
      gint strides[GST_VIDEO_MAX_PLANES] = { 640 * 3, };
      GstBuffer *yuv = new_nv12_buffer (TRUE, 640, 480, 672, 496);
      GstBuffer *rgb = new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGR,
          640, 480, 1, offsets, strides, 640 * 480 * 3);

      set_convert_caps (test.convert, direction ? rgb_caps : yuv_caps,
          direction ? yuv_caps : rgb_caps);
      submitted_calls = 0;
      fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
              direction ? rgb : yuv, direction ? yuv : rgb), GST_FLOW_OK);
      fail_unless_equals_int (submitted_calls, 1);
      fail_unless_equals_int (submitted_src.color_space_mode, 0);
      fail_unless_equals_int (submitted_dst.color_space_mode,
          direction ? cases[i].r2y : cases[i].y2r);
      gst_buffer_unref (rgb);
      gst_buffer_unref (yuv);
      g_free (yuv_caps);
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_unspecified_colorimetry_uses_video_info_defaults)
{
  const guint heights[] = { 480, 576, 578, 1080, 2160 };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint i;
  guint direction;

  for (i = 0; i < G_N_ELEMENTS (heights); i++) {
    guint height = heights[i];
    gchar *yuv_caps = g_strdup_printf (
        "video/x-raw(memory:DMABuf),format=NV12,width=640,height=%u", height);
    const gchar *rgb_caps =
        "video/x-raw(memory:DMABuf),format=BGR,width=320,height=240";
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, };
    gint strides[GST_VIDEO_MAX_PLANES] = { 320 * 3, };
    GstBuffer *yuv = new_nv12_buffer (TRUE, 640, height, 640, height);
    GstBuffer *rgb = new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGR,
        320, 240, 1, offsets, strides, 320 * 240 * 3);

    for (direction = 0; direction < 2; direction++) {
      set_convert_caps (test.convert, direction ? rgb_caps : yuv_caps,
          direction ? yuv_caps : rgb_caps);
      fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
              direction ? rgb : yuv, direction ? yuv : rgb), GST_FLOW_OK);
      fail_unless_equals_int (submitted_src.color_space_mode, 0);
      fail_unless_equals_int (submitted_dst.color_space_mode,
          direction ? (height > 576 ? IM_RGB_TO_YUV_BT709_LIMIT :
              IM_RGB_TO_YUV_BT601_LIMIT) :
          (height > 576 ? IM_YUV_TO_RGB_BT709_LIMIT : IM_YUV_TO_RGB_BT601_LIMIT));
    }
    gst_buffer_unref (rgb);
    gst_buffer_unref (yuv);
    g_free (yuv_caps);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_stride_only_does_not_request_csc)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  const gchar *caps =
      "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,colorimetry=bt709";
  GstBuffer *input = new_nv12_buffer (TRUE, 640, 480, 672, 496);
  GstBuffer *output = new_nv12_buffer (TRUE, 640, 480, 640, 480);

  set_convert_caps (test.convert, caps, caps);
  submitted_calls = 0;
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_OK);
  fail_unless_equals_int (submitted_calls, 1);
  fail_unless_equals_int (submitted_src.color_space_mode, 0);
  fail_unless_equals_int (submitted_dst.color_space_mode, 0);
  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_color_space_changes_and_unsupported_modes)
{
  const struct
  {
    GstVideoFormat input_format;
    GstVideoFormat output_format;
    const gchar *input_color;
    const gchar *output_color;
    gboolean supported;
    gint src_mode;
    gint dst_mode;
  } cases[] = {
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV16, "bt709", "bt709",
        TRUE, 0, 0},
    {GST_VIDEO_FORMAT_BGR, GST_VIDEO_FORMAT_RGBA, "sRGB", "sRGB",
        TRUE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12, "bt601", "bt709",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12, "bt709", "1:3:5:1",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_BGR, "bt2020", "sRGB",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGR, GST_VIDEO_FORMAT_NV12, "sRGB", "bt2020",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGR, GST_VIDEO_FORMAT_NV12, "2:1:7:1", "bt709",
        FALSE, 0, 0},
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstVideoInfo infos[2];
    GstBuffer *buffers[2];
    guint side;
    gchar *caps[2];
    guint64 before;
    guint64 after;

    for (side = 0; side < 2; side++) {
      GstVideoFormat format = side ? cases[i].output_format :
          cases[i].input_format;

      gst_video_info_set_format (&infos[side], format, 640, 480);
      caps[side] = g_strdup_printf (
          "video/x-raw(memory:DMABuf),format=%s,width=640,height=480,colorimetry=%s",
          gst_video_format_to_string (format),
          side ? cases[i].output_color : cases[i].input_color);
      buffers[side] = new_video_buffer (TRUE, format, 640, 480,
          GST_VIDEO_INFO_N_PLANES (&infos[side]), infos[side].offset,
          infos[side].stride, infos[side].size);
    }
    set_convert_caps (test.convert, caps[0], caps[1]);
    g_object_get (test.convert, "csc-fallback-frames", &before, NULL);
    submitted_calls = 0;
    fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
            buffers[0], buffers[1]), GST_FLOW_OK);
    fail_unless_equals_int (submitted_calls, 1);
    fail_unless_equals_int (submitted_src.color_space_mode, cases[i].src_mode);
    fail_unless_equals_int (submitted_dst.color_space_mode, cases[i].dst_mode);
    g_object_get (test.convert, "csc-fallback-frames", &after, NULL);
    fail_unless_equals_uint64 (after - before, cases[i].supported ? 0 : 1);
    for (side = 0; side < 2; side++) {
      gst_buffer_unref (buffers[side]);
      g_free (caps[side]);
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_interpolation_and_seven_argument_fallback)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  const gchar *caps = "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,colorimetry=bt709";
  GstBuffer *input = new_nv12_buffer (TRUE, 640, 480, 672, 496);
  GstBuffer *output = new_nv12_buffer (TRUE, 640, 480, 640, 480);
  gint mode;

  set_convert_caps (test.convert, caps, caps);
  g_object_get (test.convert, "interpolation", &mode, NULL);
  fail_unless_equals_int (mode, IM_INTERP_DEFAULT);
  for (mode = IM_INTERP_DEFAULT; mode <= IM_INTERP_CUBIC; mode++) {
    g_object_set (test.convert, "interpolation", mode, NULL);
    submitted_interp = -1;
    fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
            input, output), GST_FLOW_OK);
    fail_unless_equals_int (submitted_interp, mode);
  }
  rga_process_opt = NULL;
  submitted_interp = -1;
  submitted_calls = 0;
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_OK);
  fail_unless_equals_int (submitted_calls, 1);
  fail_unless_equals_int (submitted_interp, -1);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_mpp_blit_uses_im2d_and_explicit_rollback)
{
  const gint rotations[] = { 0, HAL_TRANSFORM_ROT_90,
    HAL_TRANSFORM_ROT_180, HAL_TRANSFORM_ROT_270 };
  const gint usages[] = { 0, IM_HAL_TRANSFORM_ROT_90,
    IM_HAL_TRANSFORM_ROT_180, IM_HAL_TRANSFORM_ROT_270 };
  rga_info_t src = { 0, }, dst = { 0, };
  guint8 virtual_input;
  guint i;

  gst_mpp_rga_backend_get_default ();
  rga_process_opt = fake_process_opt;
  src.fd = 11;
  dst.fd = 12;
  rga_set_rect (&src.rect, 16, 32, 640, 480, 672, 528, RK_FORMAT_YCbCr_420_SP);
  rga_set_rect (&dst.rect, 0, 0, 320, 240, 320, 240, RK_FORMAT_BGR_888);
  dst.color_space_mode = IM_YUV_TO_RGB_BT709_LIMIT;
  g_unsetenv ("GST_MPP_RGA_LEGACY_BLIT");
  legacy_calls = submitted_calls = 0;
  for (i = 0; i < G_N_ELEMENTS (rotations); i++) {
    src.rotation = rotations[i];
    fail_unless_equals_int (gst_mpp_rga_real_blit (&src, &dst, NULL), 0);
    fail_unless_equals_int (submitted_usage, usages[i] | IM_SYNC);
    fail_unless_equals_int (submitted_srect.x, 16);
    fail_unless_equals_int (submitted_srect.y, 32);
    fail_unless_equals_int (submitted_src.wstride, 672);
    fail_unless_equals_int (submitted_src.hstride, 528);
    fail_unless_equals_int (submitted_src.width, 656);
    fail_unless_equals_int (submitted_src.height, 512);
    fail_unless_equals_int (submitted_dst.color_space_mode, IM_YUV_TO_RGB_BT709_LIMIT);
    src.virAddr = &virtual_input;
    fail_unless_equals_int (gst_mpp_rga_real_blit (&src, &dst, NULL), 0);
    fail_unless_equals_int (submitted_usage, usages[i] | IM_SYNC);
    fail_unless_equals_int (submitted_srect.x, 16);
    fail_unless_equals_int (submitted_srect.y, 32);
    fail_unless_equals_int (submitted_src.width, 656);
    fail_unless_equals_int (submitted_src.height, 512);
    fail_unless_equals_int (submitted_src.wstride, 672);
    fail_unless_equals_int (submitted_src.hstride, 528);
    src.virAddr = NULL;
  }
  fail_unless_equals_int (submitted_calls, 8);
  fail_unless_equals_int (legacy_calls, 0);
  g_setenv ("GST_MPP_RGA_LEGACY_BLIT", "1", TRUE);
  fail_unless_equals_int (gst_mpp_rga_real_blit (&src, &dst, NULL), 0);
  fail_unless_equals_int (legacy_calls, 1);
  fail_unless_equals_int (submitted_calls, 8);
  g_unsetenv ("GST_MPP_RGA_LEGACY_BLIT");
}
GST_END_TEST;

GST_START_TEST (test_async_depth_property_contract_and_default_is_synchronous)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GParamSpec *pspec = g_object_class_find_property (G_OBJECT_GET_CLASS
      (test.convert), "async-depth");
  GstBuffer *input;
  GstBuffer *output;
  guint depth = G_MAXUINT;

  fail_unless (pspec != NULL);
  fail_unless (G_IS_PARAM_SPEC_UINT (pspec));
  fail_unless_equals_int (((GParamSpecUInt *) pspec)->minimum, 0);
  fail_unless_equals_int (((GParamSpecUInt *) pspec)->maximum, 1);
  fail_unless_equals_int (((GParamSpecUInt *) pspec)->default_value, 0);

  g_object_get (test.convert, "async-depth", &depth, NULL);
  fail_unless_equals_int (depth, 0);

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  fail_unless_equals_int (fake.process_async_calls, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_async_depth_one_submits_async_only_when_the_runtime_can)
{
  const gboolean capable[] = { TRUE, FALSE };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (capable); i++) {
    FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
      .async_supported = capable[i],.async_result = IM_STATUS_SUCCESS
    };
    TestConvert test = test_convert_new (&fake);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
    GstBuffer *input;
    GstBuffer *output;

    g_object_set (test.convert, "async-depth", 1, NULL);
    set_convert_caps (test.convert,
        "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
    input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
    output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
            input, output), GST_FLOW_OK);

    if (capable[i]) {
      fail_unless_equals_int (fake.process_async_calls, 1);
      fail_unless_equals_int (fake.process_calls, 0);
      fail_unless_equals_int (fake.fences_handed_out, 1);
    } else {
      fail_unless_equals_int (fake.process_async_calls, 0);
      fail_unless_equals_int (fake.process_calls, 1);
      fail_unless_equals_int (fake.fences_handed_out, 0);
    }

    gst_buffer_unref (output);
    gst_buffer_unref (input);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}

GST_END_TEST;

GST_START_TEST (test_async_submit_is_never_reached_without_a_dmabuf_pair)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstBuffer *input;
  GstBuffer *output;

  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (FALSE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);

  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fake.process_async_calls, 0);
  fail_unless_equals_int (fake.process_calls, 0);
  fail_unless_equals_int (fake.fences_handed_out, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}

GST_END_TEST;

static GstBuffer *
release_pipelined (GstRgaConvert * convert, FakeRga * fake, GstBuffer * frame)
{
  GstBuffer *out = NULL;
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);

  fail_unless (fence >= 0);
  fail_unless (fake->fences_handed_out < FAKE_RGA_MAX_FENCES);
  fake->fences[fake->fences_handed_out++] = fence;
  fail_unless_equals_int (gst_rga_convert_release_pipelined (convert, frame,
          fence, &out), GST_FLOW_OK);
  return out;
}

GST_START_TEST (test_unsignalled_fence_timeout_keeps_descriptor_owned)
{
  gint fds[2];

  fail_unless_equals_int (pipe (fds), 0);
  fail_if (gst_mpp_rga_fence_wait (fds[0], 0));
  fail_unless (fcntl (fds[0], F_GETFD) >= 0,
      "timeout must not close an outstanding hardware fence");
  close (fds[0]);
  close (fds[1]);
}

GST_END_TEST;

GST_START_TEST (test_timeout_never_returns_unfinished_output)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *frame_one = gst_buffer_new ();
  GstBuffer *frame_two = gst_buffer_new ();
  GstBuffer *out = NULL;
  gint fds[2];
  gint signalled = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  guint64 dropped = 0;

  fail_unless_equals_int (pipe (fds), 0);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame_one), fds[0], &out), GST_FLOW_OK);
  fail_unless (out == NULL);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame_two), signalled, &out), GST_FLOW_OK);
  fail_unless (out == NULL, "an unsignalled output must never reach downstream");
  fail_unless (fcntl (fds[0], F_GETFD) >= 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame_one), 2);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_int (write (fds[1], "x", 1), 1);
  test_convert_clear (&test);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame_one), 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame_two), 1);
  fail_unless (fcntl (fds[0], F_GETFD) == -1 && errno == EBADF);
  close (fds[1]);
  gst_buffer_unref (frame_one);
  gst_buffer_unref (frame_two);
}

GST_END_TEST;

GST_START_TEST (test_depth_one_holds_a_frame_and_eos_drains_it_in_order)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstPad *srcpad = GST_BASE_TRANSFORM_SRC_PAD (test.convert);
  GstPad *sinkpad = gst_pad_new ("sink", GST_PAD_SINK);
  GstCaps *caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  GstSegment segment;
  GstBuffer *frames[3];
  GstBuffer *out;
  guint i;

  gst_pad_set_chain_function (sinkpad, gst_check_chain_func);
  gst_pad_set_active (sinkpad, TRUE);
  gst_pad_set_active (srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (srcpad, sinkpad), GST_PAD_LINK_OK);
  gst_segment_init (&segment, GST_FORMAT_TIME);
  fail_unless (gst_pad_push_event (srcpad,
          gst_event_new_stream_start ("rgaconvert-async")));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_caps (caps)));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_segment (&segment)));

  g_object_set (test.convert, "async-depth", 1, NULL);
  for (i = 0; i < G_N_ELEMENTS (frames); i++) {
    frames[i] = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    GST_BUFFER_PTS (frames[i]) = i * GST_SECOND;
  }

  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frames[0]));
  fail_unless (out == NULL, "the first frame must be held, not pushed");

  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frames[1]));
  fail_unless (out == frames[0], "frame 0 must be released when 1 is submitted");
  gst_buffer_unref (out);

  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frames[2]));
  fail_unless (out == frames[1]);
  gst_buffer_unref (out);

  fail_unless_equals_int (g_list_length (buffers), 0);
  fail_unless (klass->sink_event (GST_BASE_TRANSFORM (test.convert),
          gst_event_new_eos ()));
  fail_unless_equals_int (g_list_length (buffers), 1);
  fail_unless (buffers->data == frames[2], "EOS must drain the held frame");

  fail_unless_fences_closed (&fake);

  gst_check_drop_buffers ();
  for (i = 0; i < G_N_ELEMENTS (frames); i++)
    gst_buffer_unref (frames[i]);
  gst_pad_set_active (sinkpad, FALSE);
  gst_pad_set_active (srcpad, FALSE);
  gst_pad_unlink (srcpad, sinkpad);
  gst_object_unref (sinkpad);
  gst_caps_unref (caps);
  test_convert_clear (&test);
}

GST_END_TEST;

static GstPadProbeReturn
observe_flush (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  (void) pad;
  if (GST_EVENT_TYPE (GST_PAD_PROBE_INFO_EVENT (info)) == GST_EVENT_FLUSH_START)
    g_atomic_int_inc ((gint *) data);
  return GST_PAD_PROBE_OK;
}

GST_START_TEST (test_flush_start_quarantines_input_and_output_without_waiting)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.unsignalled = TRUE
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstPad *sink = gst_pad_new ("sink", GST_PAD_SINK);
  GstBuffer *input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gint observed = 0;
  gint64 started;
  guint64 signal = 1;

  gst_pad_set_active (sink, TRUE);
  gst_pad_set_active (base->srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (base->srcpad, sink), GST_PAD_LINK_OK);
  gst_pad_add_probe (sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
      GST_PAD_PROBE_TYPE_EVENT_FLUSH, observe_flush, &observed, NULL);
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (output), 2);
  started = g_get_monotonic_time ();
  fail_unless (klass->sink_event (base, gst_event_new_flush_start ()));
  fail_unless (g_get_monotonic_time () - started < 100 * 1000);
  fail_unless_equals_int (g_atomic_int_get (&observed), 1);
  fail_unless (fcntl (fake.fences[0], F_GETFD) >= 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (output), 2);
  fail_unless (klass->sink_event (base, gst_event_new_flush_stop (TRUE)));
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (write (fake.fences[0], &signal, sizeof signal), sizeof signal);
  fail_unless (klass->sink_event (base, gst_event_new_flush_stop (TRUE)));
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (output), 1);
  fail_unless_fences_closed (&fake);
  gst_pad_unlink (base->srcpad, sink);
  gst_object_unref (sink);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}

GST_END_TEST;

typedef struct
{
  GstRgaConvert *convert;
  gint started;
  gint finished;
} StopWait;

static gpointer
stop_wait_thread (gpointer data)
{
  StopWait *wait = data;
  GstBaseTransform *base = GST_BASE_TRANSFORM (wait->convert);

  g_atomic_int_set (&wait->started, 1);
  GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base);
  g_atomic_int_set (&wait->finished, 1);
  return NULL;
}

GST_START_TEST (test_stop_retains_never_signalled_frame_past_error_deadline)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *frame = gst_buffer_new ();
  GstBuffer *out = NULL;
  GstBus *bus = gst_bus_new ();
  GstMessage *message;
  gint fds[2];
  StopWait wait = { .convert = test.convert };
  GThread *thread;

  gst_element_set_bus (GST_ELEMENT (test.convert), bus);
  fail_unless_equals_int (pipe (fds), 0);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame), fds[0], &out), GST_FLOW_OK);
  thread = g_thread_new ("stop-wait", stop_wait_thread, &wait);
  while (!g_atomic_int_get (&wait.started))
    g_usleep (1000);
  g_usleep (2200000);
  fail_unless_equals_int (g_atomic_int_get (&wait.finished), 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame), 2);
  fail_unless (fcntl (fds[0], F_GETFD) >= 0);
  message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
  fail_unless (message != NULL);
  gst_message_unref (message);
  fail_unless (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR) == NULL);
  fail_unless_equals_int (write (fds[1], "x", 1), 1);
  g_thread_join (thread);
  fail_unless_equals_int (g_atomic_int_get (&wait.finished), 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame), 1);
  fail_unless (fcntl (fds[0], F_GETFD) == -1 && errno == EBADF);
  close (fds[1]);
  gst_buffer_unref (frame);
  gst_object_unref (bus);
  test_convert_clear (&test);
}

GST_END_TEST;

static gboolean (*observed_set_caps_parent) (GstBaseTransform *, GstCaps *, GstCaps *);
static void
escaped_buffer_destroyed (gpointer data, GstMiniObject * object)
{
  (void) object;
  g_atomic_int_inc ((gint *) data);
}

GST_START_TEST (test_stop_escape_reaps_after_element_finalization)
{
  gint destroyed[2] = { 0, 0 };
  gint fences[2], signals[2];
  guint i;

  /* Leave the first fence pending while a SECOND element escapes and completes.
   * A FIFO reaper waiting on its first frame would silently leak the second. */
  for (i = 0; i < 2; i++) {
    FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.unsignalled = TRUE
    };
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
    GstBuffer *input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
    GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    GstBus *bus = gst_bus_new ();
    GstMessage *message;
    GWeakRef weak;
    gint64 begin, elapsed;
    guint errors = 0;
    gchar *expected_count = g_strdup_printf ("quarantine-escapes=%u", i + 1);

    gst_element_set_bus (GST_ELEMENT (test.convert), bus);
    g_weak_ref_init (&weak, test.convert);
    g_object_set (test.convert, "async-depth", 1, NULL);
    set_convert_caps (test.convert,
        "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
        "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
    gst_mini_object_weak_ref (GST_MINI_OBJECT (input),
        escaped_buffer_destroyed, &destroyed[i]);
    gst_mini_object_weak_ref (GST_MINI_OBJECT (output),
        escaped_buffer_destroyed, &destroyed[i]);
    fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
    fences[i] = fake.fences[0];
    signals[i] = dup (fences[i]);
    fail_unless (signals[i] >= 0);
    gst_buffer_unref (input);
    gst_buffer_unref (output);

    begin = g_get_monotonic_time ();
    fail_unless (klass->stop (base));
    elapsed = g_get_monotonic_time () - begin;
    fail_unless (elapsed >= 5 * G_USEC_PER_SEC &&
        elapsed < 6500 * 1000, "stop wait was %" G_GINT64_FORMAT " us", elapsed);
    fail_unless_equals_int (g_atomic_int_get (&destroyed[i]), 0);
    fail_unless (fcntl (fences[i], F_GETFD) >= 0);
    while ((message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR))) {
      GError *error = NULL;
      gchar *debug = NULL;

      gst_message_parse_error (message, &error, &debug);
      if (errors == 0) {
        fail_unless (strstr (error->message, "within 2 s") != NULL);
      } else {
        fail_unless (strstr (error->message, "5 s") != NULL);
        fail_unless (strstr (debug, expected_count) != NULL);
        fail_unless (strstr (debug, "escaped-frames=1") != NULL);
      }
      errors++;
      g_clear_error (&error);
      g_free (debug);
      gst_message_unref (message);
    }
    fail_unless_equals_int (errors, 2);
    g_free (expected_count);
    begin = g_get_monotonic_time ();
    fail_unless (klass->stop (base));
    test_convert_clear (&test);
    fail_unless (g_get_monotonic_time () - begin < G_USEC_PER_SEC,
        "repeated stop/finalize must not wait on escaped frames again");
    fail_unless (g_weak_ref_get (&weak) == NULL,
        "the reaper must not retain the owning element");
    g_weak_ref_clear (&weak);
    gst_object_unref (bus);
    fail_unless_equals_int (g_atomic_int_get (&destroyed[i]), 0);
  }

  /* The element AND its injected backend are gone before either fence signals.
   * This proves actual reclamation rather than detaching a permanent leak. */
  for (i = 2; i > 0; i--) {
    guint index = i - 1;
    guint64 signal = 1;
    gint64 deadline = g_get_monotonic_time () + G_USEC_PER_SEC;

    fail_unless_equals_int (write (signals[index], &signal, sizeof signal),
        sizeof signal);
    close (signals[index]);
    while (g_atomic_int_get (&destroyed[index]) != 2 &&
        g_get_monotonic_time () < deadline)
      g_usleep (1000);
    fail_unless_equals_int (g_atomic_int_get (&destroyed[index]), 2);
    fail_unless (fcntl (fences[index], F_GETFD) == -1 && errno == EBADF);
    if (index == 1)
      fail_unless_equals_int (g_atomic_int_get (&destroyed[0]), 0);
  }
}

GST_END_TEST;

GST_START_TEST (test_old_but_completed_frame_does_not_report_stop_timeout)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *out = NULL;
  GstBus *bus = gst_bus_new ();
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);

  gst_element_set_bus (GST_ELEMENT (test.convert), bus);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_new (), fence, &out), GST_FLOW_OK);
  g_usleep (2100000);
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  fail_unless (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR) == NULL,
      "frame age is not evidence that an already signalled fence timed out");
  gst_object_unref (bus);
  test_convert_clear (&test);
}

GST_END_TEST;

typedef struct
{
  GstBaseTransform *base;
  GstBuffer *input;
  GstBuffer *output;
} EscapedSubmit;

static gpointer
escaped_submit_thread (gpointer data)
{
  EscapedSubmit *submit = data;
  GstFlowReturn ret = GST_BASE_TRANSFORM_GET_CLASS (submit->base)->transform
      (submit->base, submit->input, submit->output);

  return GINT_TO_POINTER (ret);
}

GST_START_TEST (test_stop_escape_keeps_inflight_submit_alive)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.block_submit = TRUE
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  EscapedSubmit submit = { base,
    new_nv16_buffer (TRUE, 640, 480, 640, 480),
    new_nv12_buffer (TRUE, 320, 240, 320, 240)
  };
  GWeakRef weak;
  GThread *thread;
  gpointer retained;
  gint destroyed = 0;
  gint64 deadline, begin;

  g_weak_ref_init (&weak, test.convert);
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  gst_mini_object_weak_ref (GST_MINI_OBJECT (submit.input),
      escaped_buffer_destroyed, &destroyed);
  gst_mini_object_weak_ref (GST_MINI_OBJECT (submit.output),
      escaped_buffer_destroyed, &destroyed);
  thread = g_thread_new ("escaped-submit", escaped_submit_thread, &submit);
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!g_atomic_int_get (&fake.submit_entered) &&
      g_get_monotonic_time () < deadline)
    g_usleep (1000);
  fail_unless (g_atomic_int_get (&fake.submit_entered));
  gst_buffer_unref (submit.input);
  gst_buffer_unref (submit.output);
  begin = g_get_monotonic_time ();
  fail_unless (klass->stop (base));
  fail_unless (g_get_monotonic_time () - begin < 6500 * 1000);
  fail_if (klass->start (base), "restart must not race an old native submission");
  gst_object_unref (test.convert);
  retained = g_weak_ref_get (&weak);
  fail_unless (retained != NULL, "the in-flight callback must keep self alive");
  gst_object_unref (retained);
  g_usleep (200000);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 0);
  fail_unless (fcntl (fake.fences[0], F_GETFD) >= 0);
  g_atomic_int_set (&fake.submit_release, 1);
  fail_unless_equals_int (GPOINTER_TO_INT (g_thread_join (thread)),
      GST_FLOW_FLUSHING);
  fail_unless (g_weak_ref_get (&weak) == NULL);
  g_weak_ref_clear (&weak);
  gst_mpp_rga_backend_free (test.backend);
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (g_atomic_int_get (&destroyed) != 2 &&
      g_get_monotonic_time () < deadline)
    g_usleep (1000);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 2);
  fail_unless_fences_closed (&fake);
}

GST_END_TEST;

static guint observed_set_caps_calls;

static gboolean
observed_set_caps (GstBaseTransform * base, GstCaps * input, GstCaps * output)
{
  observed_set_caps_calls++;
  return observed_set_caps_parent (base, input, output);
}

static GstPadProbeReturn
record_output_order (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  GString *order = data;
  (void) pad;

  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER) {
    g_string_append_c (order, 'B');
  } else {
    switch (GST_EVENT_TYPE (GST_PAD_PROBE_INFO_EVENT (info))) {
      case GST_EVENT_TAG:
        g_string_append_c (order, 'T');
        break;
      case GST_EVENT_CUSTOM_DOWNSTREAM:
        g_string_append_c (order, 'U');
        break;
      case GST_EVENT_CAPS:
        g_string_append_c (order, 'C');
        break;
      default:
        break;
    }
  }
  return GST_PAD_PROBE_OK;
}

GST_START_TEST (test_real_transform_chain_orders_buffers_events_and_caps)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstHarness *h;
  GstBuffer *input, *out;
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GString *order = g_string_new (NULL);
  gsize before_event;
  guint before_caps;
  guint i;

  observed_set_caps_parent = klass->set_caps;
  observed_set_caps_calls = 0;
  klass->set_caps = observed_set_caps;
  gst_object_ref_sink (test.convert);
  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  g_object_set (test.convert, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_pad_add_probe (h->sinkpad, GST_PAD_PROBE_TYPE_BUFFER |
      GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, record_output_order, order, NULL);
  gst_harness_set_propose_allocator (h, allocator, NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=30/1");
  for (i = 0; i < 2; i++) {
    input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GST_BUFFER_PTS (input) = i * GST_SECOND;
    GST_BUFFER_DURATION (input) = GST_SECOND / 30;
    fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), i);
  }
  out = gst_harness_pull (h);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (out), 0);
  fail_unless_equals_uint64 (GST_BUFFER_DURATION (out), GST_SECOND / 30);
  gst_buffer_unref (out);
  before_event = order->len;
  fail_unless (gst_harness_push_event (h,
          gst_event_new_tag (gst_tag_list_new_empty ())));
  fail_unless_equals_string (order->str + before_event, "BT");
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  out = gst_harness_pull (h);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (out), GST_SECOND);
  gst_buffer_unref (out);

  input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
  before_event = order->len;
  fail_unless (gst_harness_push_event (h, gst_event_new_custom (
              GST_EVENT_CUSTOM_DOWNSTREAM, gst_structure_new_empty ("ordered"))));
  fail_unless_equals_string (order->str + before_event, "BU");
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  gst_buffer_unref (gst_harness_pull (h));

  input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
  before_event = order->len;
  before_caps = observed_set_caps_calls;
  gst_harness_set_sink_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,framerate=30/1");
  gst_harness_set_src_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=30/1");
  fail_unless_equals_string (order->str + before_event, "BC");
  fail_unless_equals_int (observed_set_caps_calls, before_caps + 1);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  out = gst_harness_pull (h);
  fail_unless_equals_int (gst_buffer_get_video_meta (out)->width, 320);
  gst_buffer_unref (out);
  input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  out = gst_harness_pull (h);
  fail_unless_equals_int (gst_buffer_get_video_meta (out)->width, 640);
  gst_buffer_unref (out);
  gst_harness_teardown (h);
  klass->set_caps = observed_set_caps_parent;
  g_string_free (order, TRUE);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_a_synchronous_frame_never_overtakes_a_pipelined_one)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstPad *srcpad = GST_BASE_TRANSFORM_SRC_PAD (test.convert);
  GstPad *sinkpad = gst_pad_new ("sink", GST_PAD_SINK);
  GstCaps *caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  GstSegment segment;
  GstBuffer *pipelined = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *immediate = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *out = NULL;

  gst_pad_set_chain_function (sinkpad, gst_check_chain_func);
  gst_pad_set_active (sinkpad, TRUE);
  gst_pad_set_active (srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (srcpad, sinkpad), GST_PAD_LINK_OK);
  gst_segment_init (&segment, GST_FORMAT_TIME);
  fail_unless (gst_pad_push_event (srcpad,
          gst_event_new_stream_start ("rgaconvert-order")));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_caps (caps)));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_segment (&segment)));

  g_object_set (test.convert, "async-depth", 1, NULL);
  fail_unless (release_pipelined (test.convert, &fake,
          gst_buffer_ref (pipelined)) == NULL);

  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (immediate), -1, &out), GST_FLOW_OK);
  fail_unless (out == immediate);
  fail_unless_equals_int (g_list_length (buffers), 1);
  fail_unless (buffers->data == pipelined,
      "the held frame must be pushed before the synchronous one is returned");
  gst_buffer_unref (out);

  fail_unless_fences_closed (&fake);

  gst_check_drop_buffers ();
  gst_buffer_unref (immediate);
  gst_buffer_unref (pipelined);
  gst_pad_set_active (sinkpad, FALSE);
  gst_pad_set_active (srcpad, FALSE);
  gst_pad_unlink (srcpad, sinkpad);
  gst_object_unref (sinkpad);
  gst_caps_unref (caps);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_flush_stop_discards_the_held_frame_and_never_pushes_it)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstPad *srcpad = GST_BASE_TRANSFORM_SRC_PAD (test.convert);
  GstPad *sinkpad = gst_pad_new ("sink", GST_PAD_SINK);
  GstBuffer *frame = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *out;

  gst_pad_set_chain_function (sinkpad, gst_check_chain_func);
  gst_pad_set_active (sinkpad, TRUE);
  gst_pad_set_active (srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (srcpad, sinkpad), GST_PAD_LINK_OK);

  g_object_set (test.convert, "async-depth", 1, NULL);
  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frame));
  fail_unless (out == NULL);

  fail_unless (klass->sink_event (GST_BASE_TRANSFORM (test.convert),
          gst_event_new_flush_stop (TRUE)));
  fail_unless_equals_int (g_list_length (buffers), 0);
  fail_unless (GST_MINI_OBJECT_REFCOUNT (frame) == 1,
      "the discarded frame must be unreffed exactly once");
  fail_unless_fences_closed (&fake);

  gst_buffer_unref (frame);
  gst_pad_set_active (sinkpad, FALSE);
  gst_pad_set_active (srcpad, FALSE);
  gst_pad_unlink (srcpad, sinkpad);
  gst_object_unref (sinkpad);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_backend_async_capability_and_fence_ownership)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_NOT_SUPPORTED
  };
  GstMppRgaIm2dRequest request = { 0, };
  GstMppRgaBackendOps sync_only = fake_ops;
  GstMppRgaBackend *backend;
  gint fence = 0;

  sync_only.async_supported = NULL;
  sync_only.process_async = NULL;
  backend = gst_mpp_rga_backend_new (&sync_only, &fake);
  fail_if (gst_mpp_rga_backend_supports_async (backend));
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_UNAVAILABLE);
  fail_unless_equals_int (fence, -1);
  gst_mpp_rga_backend_free (backend);

  backend = gst_mpp_rga_backend_new (&fake_ops, &fake);
  fail_unless (gst_mpp_rga_backend_supports_async (backend));
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_NOT_SUPPORTED);
  fail_unless (fence >= 0);
  fail_unless (gst_mpp_rga_fence_wait (fence, 1000));
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless_fences_closed (&fake);

  fake.async_result = IM_STATUS_SUCCESS;
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_SUCCESS);
  fail_unless (fence >= 0);
  fail_unless (gst_mpp_rga_fence_wait (fence, 1000));
  fail_unless (gst_mpp_rga_fence_wait (-1, 0));
  fail_unless_fences_closed (&fake);
  fake.missing_fence = TRUE;
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_BLIT_FAILED);
  fail_unless_equals_int (fence, GST_MPP_RGA_FENCE_MISSING);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fence, 0),
      GST_MPP_RGA_FENCE_PENDING);
  gst_mpp_rga_backend_free (backend);
}

GST_END_TEST;

static TestConvert
cache_convert_new (FakeRga * fake)
{
  TestConvert test;

  g_setenv ("GST_MPP_RGA_HANDLE_CACHE", "1", TRUE);
  test = test_convert_new (fake);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  return test;
}

static void
cache_transform (TestConvert * test, GstBuffer * input, GstBuffer * output)
{
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test->convert)->transform
      (GST_BASE_TRANSFORM (test->convert), input, output), GST_FLOW_OK);
}

GST_START_TEST (test_cache_reuses_handles_and_dispose_releases_every_import)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstMemory *memory = gst_buffer_peek_memory (input, 0);
  guint handle;

  cache_transform (&test, input, output);
  handle = submitted_src.handle;
  fail_unless (handle != 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (memory), 2);
  for (guint i = 0; i < 10000; i++) {
    cache_transform (&test, input, output);
    fail_unless_equals_int (submitted_src.handle, handle);
  }
  fail_unless_equals_int (import_calls, 2);
  fail_unless_equals_int (release_calls, 0);
  g_object_run_dispose (G_OBJECT (test.convert));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (release_calls, import_calls);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (memory), 1);
  test_convert_clear (&test);
  fail_unless_equals_int (release_calls, 2);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_new_fd_and_recycled_fd_import_current_bytes)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *a = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *b = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gint a_fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (a, 0));
  gint b_fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (b, 0));
  gint out_fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (output, 0));
  guint a_handle, b_handle;
  guint8 value = 0x37;

  fail_unless_equals_int (pwrite (a_fd, &value, 1, 0), 1);
  cache_transform (&test, a, output);
  a_handle = submitted_src.handle;
  value = 0xa9;
  fail_unless_equals_int (pwrite (b_fd, &value, 1, 0), 1);
  cache_transform (&test, b, output);
  b_handle = submitted_src.handle;
  fail_unless (b_handle != a_handle);
  /* Same fd AND same GstMemory wrapper, different live inode, same size. */
  fail_unless_equals_int (dup2 (b_fd, a_fd), a_fd);
  cache_transform (&test, a, output);
  fail_unless (submitted_src.handle != a_handle);
  fail_unless (submitted_src.handle != b_handle);
  fail_unless_equals_int (pread (out_fd, &value, 1, 0), 1);
  fail_unless_equals_int (value, 0xa9);
  fail_unless_equals_int (import_calls, 4);
  fail_unless_equals_int (release_calls, 1);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  gst_buffer_unref (a);
  gst_buffer_unref (b);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_lru_bound_and_import_failure_fd_fallback)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *inputs[40];
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  guint first, recent;

  for (guint i = 0; i < G_N_ELEMENTS (inputs); i++)
    inputs[i] = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  cache_transform (&test, inputs[0], output);
  first = submitted_src.handle;
  for (guint i = 1; i < G_N_ELEMENTS (inputs); i++)
    cache_transform (&test, inputs[i], output);
  recent = submitted_src.handle;
  fail_unless_equals_int (peak_imports, 32);
  fail_unless_equals_int (outstanding_imports, 32);
  cache_transform (&test, inputs[39], output);
  fail_unless_equals_int (submitted_src.handle, recent);
  cache_transform (&test, inputs[0], output);
  fail_unless (submitted_src.handle != first);
  failed_imports = 1;
  cache_transform (&test, inputs[1], output);
  fail_unless_equals_int (submitted_src.handle, 0);
  fail_unless_equals_int (submitted_dst.handle, 0);
  cache_transform (&test, inputs[1], output);
  fail_unless (submitted_src.handle != 0);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (import_calls, release_calls);
  for (guint i = 0; i < G_N_ELEMENTS (inputs); i++) {
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE
        (gst_buffer_peek_memory (inputs[i], 0)), 1);
    gst_buffer_unref (inputs[i]);
  }
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_default_off_and_stop_restart_reimport)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBaseTransformClass *klass;
  guint handle;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  cache_transform (&test, input, output);
  fail_unless_equals_int (import_calls, 0);
  fail_unless_equals_int (submitted_src.handle, 0);
  fail_unless_equals_int (submitted_dst.handle, 0);
  test_convert_clear (&test);
  test = cache_convert_new (&fake);
  klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  cache_transform (&test, input, output);
  handle = submitted_src.handle;
  fail_unless (klass->stop (GST_BASE_TRANSFORM (test.convert)));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless (klass->start (GST_BASE_TRANSFORM (test.convert)));
  cache_transform (&test, input, output);
  fail_unless (submitted_src.handle != handle);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_real_pool_recycles_without_reimport)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBufferPool *pool = gst_video_buffer_pool_new ();
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstStructure *config = gst_buffer_pool_get_config (pool);
  GstCaps *caps = caps_from_string
      ("video/x-raw,format=NV16,width=320,height=240");
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  guint first = 0;

  gst_buffer_pool_config_set_params (config, caps, 320 * 240 * 2, 1, 1);
  gst_buffer_pool_config_set_allocator (config, allocator, NULL);
  fail_unless (gst_buffer_pool_set_config (pool, config));
  fail_unless (gst_buffer_pool_set_active (pool, TRUE));
  for (guint i = 0; i < 20; i++) {
    GstBuffer *input;
    fail_unless_equals_int (gst_buffer_pool_acquire_buffer (pool, &input, NULL),
        GST_FLOW_OK);
    cache_transform (&test, input, output);
    if (!first)
      first = submitted_src.handle;
    fail_unless_equals_int (submitted_src.handle, first);
    gst_buffer_unref (input);
  }
  fail_unless_equals_int (import_calls, 2);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless (gst_buffer_pool_set_active (pool, FALSE));
  gst_object_unref (pool);
  gst_object_unref (allocator);
  gst_caps_unref (caps);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_size_and_layout_changes_invalidate_import)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 256);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstVideoMeta *meta = gst_buffer_get_video_meta (input);
  gint fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (input, 0));
  guint handle;

  cache_transform (&test, input, output);
  handle = submitted_src.handle;
  meta->offset[1] = 320 * 240;
  cache_transform (&test, input, output);
  fail_unless (submitted_src.handle != handle);
  handle = submitted_src.handle;
  fail_unless_equals_int (ftruncate (fd, 320 * 256 * 2 + 4096), 0);
  cache_transform (&test, input, output);
  fail_unless (submitted_src.handle != handle);
  fail_unless_equals_int (import_calls, 4);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_quarantined_imports_survive_eviction_and_caps_change)
{
  FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .unsignalled = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint src, dst;
  guint64 signal = 1;

  g_object_set (test.convert, "async-depth", 1, NULL);
  cache_transform (&test, input, output);
  src = fake.last_request.src_handle;
  dst = fake.last_request.dst_handle;
  fail_unless (src && dst);
  klass->sink_event (GST_BASE_TRANSFORM (test.convert), gst_event_new_flush_start ());
  klass->sink_event (GST_BASE_TRANSFORM (test.convert), gst_event_new_flush_stop (TRUE));
  g_object_set (test.convert, "async-depth", 0, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  for (guint i = 0; i < 50; i++) {
    GstBuffer *next = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GstBuffer *out = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    cache_transform (&test, next, out);
    gst_buffer_unref (next);
    gst_buffer_unref (out);
    fail_unless (imported_fds[src] >= 0 && imported_fds[dst] >= 0);
    fail_unless (outstanding_imports <= 32);
  }
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (write (fake.fences[0], &signal, sizeof signal), sizeof signal);
  fail_unless (klass->stop (GST_BASE_TRANSFORM (test.convert)));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (import_calls, release_calls);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 1);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

typedef struct
{
  GMutex lock;
  GCond cond;
  gboolean entered, resume;
  guint handle;
  TestConvert *test;
  GstBuffer *input, *output;
} CacheSubmit;

static gint
held_cache_process (const GstMppRgaIm2dRequest * request, gpointer data)
{
  CacheSubmit *held = data;

  g_mutex_lock (&held->lock);
  if (!held->entered) {
    held->entered = TRUE;
    held->handle = request->src_handle;
    g_cond_broadcast (&held->cond);
    while (!held->resume)
      g_cond_wait (&held->cond, &held->lock);
    g_mutex_lock (&import_lock);
    fail_unless (imported_fds[held->handle] >= 0);
    g_mutex_unlock (&import_lock);
  }
  g_mutex_unlock (&held->lock);
  return IM_STATUS_SUCCESS;
}

static gboolean
cache_probe (gpointer data, GstMppRgaDriverVersion * version, gint * error)
{
  FakeRga fake = { .available = TRUE };
  (void) data;
  return fake_probe (&fake, version, error);
}

static gpointer
cache_submit_thread (gpointer data)
{
  CacheSubmit *held = data;
  cache_transform (held->test, held->input, held->output);
  return NULL;
}

GST_START_TEST (test_cache_eviction_during_concurrent_submission_keeps_lease)
{
  FakeRga fake = { .available = TRUE };
  TestConvert test = cache_convert_new (&fake);
  CacheSubmit held = { .test = &test };
  GstMppRgaBackendOps ops = fake_ops;
  GThread *thread;

  ops.probe = cache_probe;
  ops.process = held_cache_process;
  gst_mpp_rga_backend_free (test.backend);
  test.backend = gst_mpp_rga_backend_new (&ops, &held);
  gst_rga_convert_set_backend_for_test (test.convert, test.backend);
  g_mutex_init (&held.lock);
  g_cond_init (&held.cond);
  held.input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  held.output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  thread = g_thread_new ("held-cache-submit", cache_submit_thread, &held);
  g_mutex_lock (&held.lock);
  while (!held.entered)
    g_cond_wait (&held.cond, &held.lock);
  g_mutex_unlock (&held.lock);
  for (guint i = 0; i < 40; i++) {
    GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    cache_transform (&test, input, output);
    gst_buffer_unref (input);
    gst_buffer_unref (output);
  }
  fail_unless (held.handle != 0);
  fail_unless (imported_fds[held.handle] >= 0);
  fail_unless_equals_int (peak_imports, 32);
  g_mutex_lock (&held.lock);
  held.resume = TRUE;
  g_cond_broadcast (&held.cond);
  g_mutex_unlock (&held.lock);
  g_thread_join (thread);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  fail_unless_equals_int (outstanding_imports, 0);
  gst_buffer_unref (held.input);
  gst_buffer_unref (held.output);
  g_mutex_clear (&held.lock);
  g_cond_clear (&held.cond);
}
GST_END_TEST;

GST_START_TEST (test_readable_error_fence_is_not_successful_completion)
{
  gint fence = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  guint64 signal = 1;
  struct pollfd pfd = { fence, POLLIN, 0 };

  fail_unless (fence >= 0);
  g_atomic_int_set (&fake_sync_status, -EIO);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fence, 0),
      GST_MPP_RGA_FENCE_PENDING);
  fail_unless_equals_int (g_atomic_int_get (&fake_sync_queries), 0);
  fail_unless_equals_int (write (fence, &signal, sizeof signal), sizeof signal);
  fail_unless_equals_int (poll (&pfd, 1, 0), 1);
  fail_unless_equals_int (pfd.revents, POLLIN);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fence, 0),
      GST_MPP_RGA_FENCE_ERROR);
  fail_unless (fcntl (fence, F_GETFD) >= 0, "status query must not close fd");
  fail_if (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);
  g_atomic_int_set (&fake_sync_status, 1);
}

GST_END_TEST;

GST_START_TEST (test_error_fence_reclaims_quarantine_without_early_release)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.unsignalled = TRUE
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gint destroyed = 0;
  gint fence, signal_fd;
  guint64 signal = 1;
  gint64 deadline;

  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  gst_mini_object_weak_ref (GST_MINI_OBJECT (input),
      escaped_buffer_destroyed, &destroyed);
  gst_mini_object_weak_ref (GST_MINI_OBJECT (output),
      escaped_buffer_destroyed, &destroyed);
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fence = fake.fences[0];
  signal_fd = dup (fence);
  fail_unless (signal_fd >= 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  g_atomic_int_set (&fake_sync_status, -EIO);
  if (__i__) {
    fail_unless (klass->stop (base));
    test_convert_clear (&test);
  } else {
    klass->sink_event (base, gst_event_new_flush_start ());
  }
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 0);
  fail_unless_equals_int (g_atomic_int_get (&fake_sync_queries), 0);
  fail_unless (fcntl (fence, F_GETFD) >= 0);
  fail_unless_equals_int (write (signal_fd, &signal, sizeof signal), sizeof signal);
  close (signal_fd);
  if (!__i__) {
    klass->sink_event (base, gst_event_new_flush_stop (TRUE));
    test_convert_clear (&test);
  }
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (g_atomic_int_get (&destroyed) != 2 && g_get_monotonic_time () < deadline)
    g_usleep (1000);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 2);
  fail_unless (g_atomic_int_get (&fake_sync_queries) > 0);
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);
}

GST_END_TEST;

GST_START_TEST (test_readable_fence_requires_verified_terminal_status)
{
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  gint fds[2];

  fail_unless (fence >= 0);
  g_atomic_int_set (&fake_sync_status, 0);
  fail_if (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless (fcntl (fence, F_GETFD) >= 0);
  g_atomic_int_set (&fake_sync_status, 1);
  g_atomic_int_set (&fake_sync_errno, ENOTTY);
  fail_if (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless (fcntl (fence, F_GETFD) >= 0);
  g_atomic_int_set (&fake_sync_errno, 0);
  g_atomic_int_set (&fake_sync_interrupts, 1);
  g_atomic_int_set (&fake_sync_queries, 0);
  fail_unless (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless_equals_int (g_atomic_int_get (&fake_sync_queries), 2);
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);

  /* A broken fd is not evidence of DMA completion, even with POLLHUP. */
  fail_unless_equals_int (pipe (fds), 0);
  close (fds[1]);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fds[0], 0),
      GST_MPP_RGA_FENCE_PENDING);
  fail_unless (fcntl (fds[0], F_GETFD) >= 0);
  close (fds[0]);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fds[0], 0),
      GST_MPP_RGA_FENCE_PENDING);
}

GST_END_TEST;

GST_START_TEST (test_error_fence_drops_output_and_releases_terminal_frame)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *frame = gst_buffer_new ();
  GstBuffer *next = gst_buffer_new ();
  GstBuffer *out = NULL;
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  guint64 dropped = 0;

  fail_unless (fence >= 0);
  g_atomic_int_set (&fake_sync_status, -EBUSY);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame), fence, &out), GST_FLOW_OK);
  fail_unless (out == NULL);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (next), -1, &out), GST_FLOW_ERROR);
  fail_unless (out == NULL, "error-signalled pixels must never be returned");
  g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame), 1);
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);
  test_convert_clear (&test);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (next), 1);
  gst_buffer_unref (frame);
  gst_buffer_unref (next);
  g_atomic_int_set (&fake_sync_status, 1);
}

GST_END_TEST;

static GstFlowReturn
fit_nv12 (TestConvert * test, gint width, gint height, gint w, gint h)
{
  g_autofree gchar *src = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=NV12,width=%d,height=%d,colorimetry=bt709", width, height);
  g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=NV12,width=%d,height=%d,colorimetry=bt709", w, h);
  g_autoptr (GstBuffer) input = new_nv12_buffer (TRUE, width, height,
      GST_ROUND_UP_16 (width), height);
  g_autoptr (GstBuffer) output = new_nv12_buffer (TRUE, w, h,
      GST_ROUND_UP_16 (w), h);

  set_convert_caps (test->convert, src, dst);
  return GST_BASE_TRANSFORM_GET_CLASS (test->convert)->transform (
      GST_BASE_TRANSFORM (test->convert), input, output);
}

GST_START_TEST (test_fit_even_side_bars_at_rga_minimum)
{
  /* Odd nominal margins cannot be submitted. Center on the preceding
   * even column and give the spare pair to the right. A single narrow
   * side requires painting the entire canvas clockwise. */
  const struct {
    gint nominal, left, right;
    gboolean scratch;
  } cases[] = {
    {65, 64, 66, TRUE}, {66, 66, 66, TRUE},
    {67, 66, 68, TRUE}, {68, 68, 68, FALSE}
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstMppRgaIm2dRequest *jobs = fake.jobs;

  TestDmaAllocator *allocator = fit_allocator (&test);
  g_object_set (test.convert, "fit", TRUE, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    gint width = 320 + 2 * cases[i].nominal;
    gint left = cases[i].left, right = cases[i].right;

    expect_tile (allocator, cases[i].scratch ? 320 : right,
        cases[i].scratch ? right : 320);
    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 320, 320, width, 320), GST_FLOW_OK);
    check_bar_source (jobs, allocator);
    check_bar_source (jobs + 1, allocator);
    fail_unless_equals_int (jobs[0].src_rect_width, cases[i].scratch ? 320 : 68);
    fail_unless_equals_int (jobs[1].src_rect_width, cases[i].scratch ? 320 : 68);
    if (cases[i].scratch) {
      fail_unless_equals_int (fake.job_count, 4);
      check_job (jobs, 0, 0, 320, left);
      check_job (jobs + 1, 0, left + 320, 320, right);
      check_job (jobs + 2, 0, left, 320, 320);
      check_job (jobs + 3, 0, 0, width, 320);
      fail_unless_equals_int (jobs[2].usage, IM_HAL_TRANSFORM_ROT_90);
      fail_unless_equals_int (jobs[3].usage, IM_HAL_TRANSFORM_ROT_270);
      fail_unless_equals_int (jobs[3].src_rect_width, 320);
      fail_unless_equals_int (jobs[3].src_rect_height, width);
    } else {
      fail_unless_equals_int (fake.job_count, 3);
      check_job (jobs, 0, 0, left, 320);
      check_job (jobs + 1, left + 320, 0, right, 320);
      check_job (jobs + 2, left, 0, 320, 320);
      fail_unless_equals_int (jobs[2].usage, 0);
    }
    g_print ("SIDE %d -> %d/%d jobs=%u\n", cases[i].nominal, left, right,
        fake.job_count);
  }
  /* A side wider than the old fixed tile. */
  expect_tile (allocator, 546, 320);
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 1412, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_job (jobs, 0, 0, 546, 320);
  check_job (jobs + 1, 866, 0, 546, 320);
  for (guint i = 0; i < 2; i++) {
    check_bar_source (jobs + i, allocator);
    fail_unless_equals_int (jobs[i].src_rect_width, 546);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

/* Every byte of the padded NV12 tile the bars are copied from. */
static void
check_nv12_tile (const GstMppRgaIm2dRequest * bar, guint8 luma, gint pixels)
{
  const gint size = pixels * 3 / 2;
  g_autofree guint8 *bytes = g_malloc (size);

  fail_unless_equals_int (bar->src_format, RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (pread (bar->src_fd, bytes, size, 0), size);
  for (gint k = 0; k < size; k++)
    if (bytes[k] != (k < pixels ? luma : 128))
      fail ("tile byte %d = %u, luma should be %u", k, bytes[k], luma);
}

GST_START_TEST (test_fit_repaints_black_and_replaces_tile_on_color_change)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  const gchar *formats[] = {"NV12,colorimetry=bt709",
    "NV12,colorimetry=1:3:5:1", "BGRA,colorimetry=sRGB"};
  g_autoptr (GstBuffer) input = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
  guint i, j;

  g_object_set (test.convert, "fit", TRUE, NULL);
  for (i = 0; i < G_N_ELEMENTS (formats); i++) {
    g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=%s,width=1920,height=1080", formats[i]);
    gsize offsets[GST_VIDEO_MAX_PLANES] = {0};
    gint strides[GST_VIDEO_MAX_PLANES] = {1920 * 4};
    g_autoptr (GstBuffer) output = i == 2 ?
        new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA, 1920, 1080, 1,
            offsets, strides, 1920 * 1080 * 4) :
        new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
    gint size = i == 2 ? 656 * 1088 * 4 : 656 * 1088 * 3 / 2;
    g_autofree guint8 *bytes = g_malloc (size);

    expect_tile (allocator, 656, 1080);
    set_convert_caps (test.convert, "video/x-raw(memory:DMABuf),format=NV12,"
        "width=1080,height=1920,colorimetry=bt709", dst);
    for (j = 0; j < 2; j++) {
      GstMppRgaIm2dRequest *bar = fake.jobs;
      gint k;

      fake.job_count = 0;
      cache_transform (&test, input, output);
      fail_unless_equals_int (fake.job_count, 3);
      check_job (bar, 0, 0, 656, 1080);
      check_job (bar + 1, 1264, 0, 656, 1080);
      check_job (bar + 2, 656, 0, 608, 1080);
      fail_unless_equals_int (bar->src_fd, bar[1].src_fd);
      fail_unless_equals_int (bar[2].src_fd,
          gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (input, 0)));
      for (k = 0; k < 3; k++)
        fail_unless_equals_int (bar[k].dst_fd,
            gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (output, 0)));
      for (k = 0; k < 2; k++) {
        check_bar_source (bar + k, allocator);
        fail_unless_equals_int (bar[k].src_width, 656);
        fail_unless_equals_int (bar[k].src_height, 1088);
        fail_unless_equals_int (bar[k].src_format,
            i == 2 ? RK_FORMAT_BGRA_8888 : RK_FORMAT_YCbCr_420_SP);
        fail_unless_equals_int (bar[k].dst_format, bar[k].src_format);
        fail_unless_equals_int (bar[k].src_rect_width, 656);
        fail_unless_equals_int (bar[k].src_rect_height, 1080);
        fail_unless_equals_int (bar[k].usage, 0);
        fail_unless_equals_int (bar[k].dst_color_space_mode, 0);
      }
      fail_unless_equals_int (allocator->tiles, i + 1);
      fail_unless_equals_int (pread (bar->src_fd, bytes, size, 0), size);
      for (k = 0; k < size; k++) {
        guint8 expected = i == 2 ? (k % 4 == 3 ? 255 : 0) :
            (k < 656 * 1088 ? (i ? 0 : 16) : 128);
        if (bytes[k] != expected)
          fail ("%s tile byte %d = %u, expected %u", formats[i], k,
              bytes[k], expected);
      }
      g_print ("BLACK %s frame %u: %d bytes checked\n", formats[i], j, size);
    }
  }
  {
    /* An output that states no range is painted too, here in limited range. */
    g_autoptr (GstBuffer) output = new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
    GstMppRgaIm2dRequest *bar = fake.jobs;
    guint before = fake.process_calls;
    guint tiles = allocator->tiles;

    fake.job_count = 0;
    set_convert_caps (test.convert, "video/x-raw,format=NV12,width=1080,"
        "height=1920", "video/x-raw,format=NV12,width=1920,height=1080,"
        "colorimetry=0:3:5:1");
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test.convert)->transform
        (GST_BASE_TRANSFORM (test.convert), input, output), GST_FLOW_OK);
    fail_unless_equals_int (fake.process_calls, before + 3);
    fail_unless_equals_int (fake.job_count, 3);
    check_job (bar, 0, 0, 656, 1080);
    check_job (bar + 1, 1264, 0, 656, 1080);
    check_job (bar + 2, 656, 0, 608, 1080);
    fail_unless_equals_int (allocator->tiles, tiles + 1);
    for (i = 0; i < 2; i++) {
      check_bar_source (bar + i, allocator);
      check_nv12_tile (bar + i, 16, 656 * 1088);
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

static GstBuffer *
new_bgra_buffer (guint width, guint height)
{
  /* Fit takes BGRA with a pitch in multiples of four pixels. */
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
  gint strides[GST_VIDEO_MAX_PLANES] = { GST_ROUND_UP_4 (width) * 4 };

  return new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA, width, height, 1,
      offsets, strides, strides[0] * height);
}

GST_START_TEST (test_fit_paints_bars_when_the_output_states_no_range)
{
  /* The first case is a 1440x1080 decoder frame on the board: both sides
   * leave the range out. The bars have the levels the picture carries. */
  const struct
  {
    const gchar *input, *output;
    guint8 luma;
  } cases[] = {
    {"NV12,colorimetry=0:3:0:0", "0:3:0:0", 16},
    {"NV12,colorimetry=2:3:0:0", "0:3:0:0", 16},
    {"NV12,colorimetry=1:3:0:0", "0:3:0:0", 0},
    {"BGRA,colorimetry=sRGB", "0:3:0:0", 16},
    /* A range the output states wins over the input's. */
    {"NV12,colorimetry=1:3:0:0", "2:3:0:0", 16},
    {"NV12,colorimetry=0:3:0:0", "1:3:0:0", 0},
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    gboolean rgb = g_str_has_prefix (cases[i].input, "BGRA");
    g_autoptr (GstBuffer) input = rgb ? new_bgra_buffer (1440, 1080) :
        new_nv12_buffer (TRUE, 1440, 1080, 1440, 1088);
    g_autoptr (GstBuffer) output = new_nv12_buffer (TRUE, 1920, 1080, 1920, 1080);
    g_autofree gchar *src = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=%s,width=1440,height=1080,pixel-aspect-ratio=1/1", cases[i].input);
    g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=NV12,width=1920,height=1080,pixel-aspect-ratio=1/1,"
        "colorimetry=%s", cases[i].output);
    const GstMppRgaIm2dRequest *picture = &fake.jobs[2];

    expect_tile (alloc, 240, 1080);
    if (!rgb)
      fail_unless_equals_uint64 (gst_buffer_get_video_meta (input)->offset[1],
          1566720);
    fail_unless_equals_uint64 (gst_buffer_get_video_meta (output)->offset[1],
        2073600);
    g_object_set (test.convert, "fit", TRUE, NULL);
    set_convert_caps (test.convert, src, dst);
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test.convert)->transform
        (GST_BASE_TRANSFORM (test.convert), input, output), GST_FLOW_OK);
    fail_unless_equals_int (fake.job_count, 3);
    check_job (&fake.jobs[0], 0, 0, 240, 1080);
    check_job (&fake.jobs[1], 1680, 0, 240, 1080);
    check_job (picture, 240, 0, 1440, 1080);
    fail_unless_equals_int (picture->src_fd,
        gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (input, 0)));
    fail_unless_equals_int (picture->src_wstride, 1440);
    fail_unless_equals_int (picture->src_hstride, rgb ? 1080 : 1088);
    fail_unless_equals_int (picture->dst_fd,
        gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (output, 0)));
    fail_unless_equals_int (picture->dst_wstride, 1920);
    fail_unless_equals_int (picture->dst_hstride, 1080);
    /* Equal colorimetry is no conversion, even when it leaves fields out. */
    if (i == 0)
      fail_if (picture->csc_fallback);
    fail_unless_equals_int (alloc->tiles, 1);
    check_nv12_tile (&fake.jobs[0], cases[i].luma, 240 * 1088);
    fail_unless_equals_int (fake.jobs[1].src_fd, fake.jobs[0].src_fd);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_plans_every_job_without_a_stated_range)
{
  /* The extra reduction, the rotated canvas and an RGB output leave nothing
   * else that needs a range. */
  for (guint bgra = 0; bgra < 2; bgra++) {
    FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    g_autoptr (GstBuffer) input = new_nv12_buffer (TRUE, 2880, 2880, 2880, 2880);
    g_autoptr (GstBuffer) output = bgra ? new_bgra_buffer (386, 320) : NULL;
    g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=%s,width=386,height=320", bgra ? "BGRA,colorimetry=sRGB" :
        "NV12,colorimetry=0:3:0:0");
    guint64 fallbacks = 0;

    expect_tile (alloc, 320, 34);
    if (!output)
      output = new_nv12_buffer (TRUE, 386, 320, 400, 320);
    g_object_set (test.convert, "fit", TRUE, NULL);
    set_convert_caps (test.convert, "video/x-raw(memory:DMABuf),format=NV12,"
        "width=2880,height=2880,colorimetry=0:3:0:0", dst);
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test.convert)->transform
        (GST_BASE_TRANSFORM (test.convert), input, output), GST_FLOW_OK);
    fail_unless_equals_int (fake.job_count, 5);
    check_bar_source (&fake.jobs[0], alloc);
    check_bar_source (&fake.jobs[1], alloc);
    check_job (&fake.jobs[4], 0, 0, 386, 320);
    /* Only YUV to RGB needs a matrix; librga's default is used and counted. */
    g_object_get (test.convert, "csc-fallback-frames", &fallbacks, NULL);
    fail_unless_equals_uint64 (fallbacks, bgra);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_reduction_boundary_and_rotated_scale)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstMppRgaIm2dRequest *jobs = fake.jobs;
  const gint sizes[][2] = {{360, 640}, {270, 480}};
  guint i;

  fit_allocator (&test);
  g_object_set (test.convert, "fit", TRUE, NULL);
  for (i = 0; i < G_N_ELEMENTS (sizes); i++) {
    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 2160, 3840, sizes[i][0],
            sizes[i][1]), GST_FLOW_OK);
    fail_unless_equals_int (fake.job_count, 1);
    check_job (jobs, 0, 0, sizes[i][0], sizes[i][1]);
  }
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 2160, 3840, 640, 360), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 4);
  check_job (jobs, 0, 0, 218, 360);
  check_job (jobs + 1, 420, 0, 220, 360);
  check_job (jobs + 2, 0, 0, 270, 480);
  check_job (jobs + 3, 218, 0, 202, 360);
  fail_unless_equals_int (jobs[2].dst_format, RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (jobs[2].dst_fd, jobs[3].src_fd);
  fail_unless_equals_int (jobs[3].src_rect_width, 270);
  fail_unless_equals_int (jobs[3].src_rect_height, 480);
  fake.job_count = 0;
  g_object_set (test.convert, "rotation", 90, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 3840, 2160, 360, 640), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 1);
  check_job (jobs, 0, 0, 360, 640);
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 3840, 2160, 180, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 2);
  check_job (jobs, 0, 0, 480, 270);
  check_job (jobs + 1, 0, 0, 180, 320);
  fail_unless_equals_int (jobs[1].usage, IM_HAL_TRANSFORM_ROT_90);
  /* Neither dimension is a proxy for the other. Just two extra source
   * pixels on one axis require a second pass even with identical DAR. */
  g_object_set (test.convert, "rotation", 0, NULL);
  for (i = 0; i < 2; i++) {
    gint width = i ? 2560 : 2562, height = i ? 2562 : 2560;
    g_autofree gchar *src = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d,pixel-aspect-ratio=%d/%d", width, height,
        height, width);
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, width, height,
        GST_ROUND_UP_16 (width), height);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 320, 320, 320, 320);

    set_convert_caps (test.convert, src,
        "video/x-raw,format=NV12,width=320,height=320");
    fake.job_count = 0;
    cache_transform (&test, in, out);
    fail_unless_equals_int (fake.job_count, 2);
    check_job (jobs, 0, 0, i ? 320 : 322, i ? 322 : 320);
    check_job (jobs + 1, 0, 0, 320, 320);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

static void
check_nv12_scratch (const GstMppRgaIm2dRequest *writer,
    const GstMppRgaIm2dRequest *reader, gint width, gint height,
    gint pitch, gint rows, gint uv_offset)
{
  struct stat info;

  fail_unless_equals_int (writer->dst_fd, reader->src_fd);
  fail_unless_equals_int (writer->dst_format, RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (reader->src_format, RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (writer->dst_width, width);
  fail_unless_equals_int (writer->dst_height, height);
  fail_unless_equals_int (reader->src_width, width);
  fail_unless_equals_int (reader->src_height, height);
  fail_unless_equals_int (reader->src_x, 0);
  fail_unless_equals_int (reader->src_y, 0);
  fail_unless_equals_int (reader->src_rect_width, width);
  fail_unless_equals_int (reader->src_rect_height, height);
  fail_unless_equals_int (writer->dst_wstride, pitch);
  fail_unless_equals_int (reader->src_wstride, pitch);
  fail_unless_equals_int (writer->dst_hstride, rows);
  fail_unless_equals_int (reader->src_hstride, rows);
  fail_unless_equals_int (writer->dst_wstride * writer->dst_hstride, uv_offset);
  fail_unless_equals_int (reader->src_wstride * reader->src_hstride, uv_offset);
  fail_unless_equals_int (fstat (reader->src_fd, &info), 0);
  fail_unless_equals_uint64 (info.st_size, uv_offset + uv_offset / 2);
  g_print ("NV12 scratch %dx%d pitch=%d rows=%d UV=%d\n", width, height,
      pitch, rows, uv_offset);
}

typedef enum { CAMERA, TILE, REDUCED, CANVAS, OUTPUT } FitSurface;

typedef struct {
  gint fd;
  GstVideoFormat format;
  gint width, height, pitch, rows;
} ExpectedImage;

typedef struct {
  GstMppRgaOperation operation;
  FitSurface from, to;
  im_rect src, dst;
  gint usage;
  gboolean async;
} ExpectedJob;

static gint
buffer_fd (GstBuffer *buffer)
{
  return gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (buffer, 0));
}

/* These cases negotiate BT.709 NV12 input and BT.709 NV12 or sRGB BGRA
 * output. The expected layout comes from the fixture, never from a job. */
static void
check_request_list (const FakeRga *fake, const ExpectedImage images[],
    const ExpectedJob jobs[], guint count)
{
  const GstVideoColorimetry yuv = {GST_VIDEO_COLOR_RANGE_16_235,
    GST_VIDEO_COLOR_MATRIX_BT709, GST_VIDEO_TRANSFER_BT709,
    GST_VIDEO_COLOR_PRIMARIES_BT709};
  const GstVideoColorimetry rgb = {GST_VIDEO_COLOR_RANGE_0_255,
    GST_VIDEO_COLOR_MATRIX_RGB, GST_VIDEO_TRANSFER_SRGB,
    GST_VIDEO_COLOR_PRIMARIES_BT709};

  fail_unless_equals_int (fake->process_calls + fake->process_async_calls, count);
  fail_unless_equals_int (fake->job_count, count);
  for (guint i = 0; i < count; i++) {
    const ExpectedJob *job = &jobs[i];
    const ExpectedImage *src = &images[job->from], *dst = &images[job->to];
    const GstMppRgaIm2dRequest *actual = &fake->jobs[i];
    gboolean from_rgb = src->format == GST_VIDEO_FORMAT_BGRA;
    gboolean to_rgb = dst->format == GST_VIDEO_FORMAT_BGRA;
    gboolean image = job->operation == GST_MPP_RGA_OP_CONVERT ||
        job->operation == GST_MPP_RGA_OP_REDUCE;

    fail_unless_equals_int (fake->keys[i].operation, job->operation);
    fail_unless_equals_int (fake->keys[i].in_format, src->format);
    fail_unless_equals_int (fake->keys[i].out_format, dst->format);
    fail_unless_equals_int (fake->asynchronous[i], job->async);
    fail_unless_equals_int (actual->src_fd, src->fd);
    fail_unless_equals_int (actual->dst_fd, dst->fd);
    fail_unless_equals_int (actual->src_handle, 0);
    fail_unless_equals_int (actual->dst_handle, 0);
    fail_unless_equals_int (actual->src_format,
        from_rgb ? RK_FORMAT_BGRA_8888 : RK_FORMAT_YCbCr_420_SP);
    fail_unless_equals_int (actual->dst_format,
        to_rgb ? RK_FORMAT_BGRA_8888 : RK_FORMAT_YCbCr_420_SP);
    fail_unless_equals_int (actual->src_width, src->width);
    fail_unless_equals_int (actual->src_height, src->height);
    fail_unless_equals_int (actual->src_wstride, src->pitch);
    fail_unless_equals_int (actual->src_hstride, src->rows);
    fail_unless_equals_int (actual->dst_width, dst->width);
    fail_unless_equals_int (actual->dst_height, dst->height);
    fail_unless_equals_int (actual->dst_wstride, dst->pitch);
    fail_unless_equals_int (actual->dst_hstride, dst->rows);
    fail_unless_equals_int (actual->src_x, job->src.x);
    fail_unless_equals_int (actual->src_y, job->src.y);
    fail_unless_equals_int (actual->src_rect_width, job->src.width);
    fail_unless_equals_int (actual->src_rect_height, job->src.height);
    check_job (actual, job->dst.x, job->dst.y, job->dst.width, job->dst.height);
    fail_unless_equals_int (actual->usage, job->usage);
    fail_unless_equals_int (actual->core_mask, GST_RGA_CORE_RGA3_CORE1);
    fail_unless_equals_int (actual->priority, 4);
    fail_unless_equals_int (actual->interp, image ? IM_INTERP_CUBIC : IM_INTERP_DEFAULT);
    fail_unless_equals_int (actual->src_color_space_mode, IM_COLOR_SPACE_DEFAULT);
    fail_unless_equals_int (actual->dst_color_space_mode,
        !from_rgb && to_rgb ? IM_YUV_TO_RGB_BT709_LIMIT : IM_COLOR_SPACE_DEFAULT);
    fail_unless (gst_video_colorimetry_is_equal (&actual->colorspace_in,
            from_rgb ? &rgb : &yuv));
    fail_unless (gst_video_colorimetry_is_equal (&actual->colorspace_out,
            to_rgb ? &rgb : &yuv));
    fail_if (actual->csc_fallback);
  }
}

static void
check_pending_images (TestConvert *test, const FakeRga *fake,
    const ExpectedImage images[])
{
  guint64 signal = 1;
  GstBaseTransform *base = GST_BASE_TRANSFORM (test->convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);

  fail_unless_equals_int (fake->fences_handed_out, 1);
  for (guint phase = 0; phase < 2; phase++) {
    if (phase)
      inject_flush_pair (base);
    fail_unless_equals_int (gst_mpp_rga_fence_status (fake->fences[0], 0),
        GST_MPP_RGA_FENCE_PENDING);
    for (guint i = TILE; i <= CANVAS; i++) {
      const ExpectedImage *img = &images[i];
      struct stat st;
      if (!img->width)
        continue;
      fail_unless_equals_int (fstat (img->fd, &st), 0);
      fail_unless_equals_uint64 (st.st_size,
          img->format == GST_VIDEO_FORMAT_BGRA ? img->pitch * img->rows * 4 :
          img->pitch * img->rows * 3 / 2);
    }
  }
  fail_unless_equals_int (write (fake->fences[0], &signal, sizeof signal), sizeof signal);
  klass->sink_event (base, gst_event_new_flush_stop (TRUE));
  fail_unless_fences_closed (fake);
  for (guint i = REDUCED; i <= CANVAS; i++)
    if (images[i].width)
      fail_unless (fcntl (images[i].fd, F_GETFD) == -1 && errno == EBADF);
}

static void
configure_request_case (TestConvert *test, guint depth)
{
  g_object_set (test->convert, "fit", TRUE, "async-depth", depth,
      "core-mask", GST_RGA_CORE_RGA3_CORE1, "priority", 4,
      "interpolation", IM_INTERP_CUBIC, NULL);
}

/* Construct the picture and margins independently. An exact full-span
 * rectangle for each nonempty margin proves coverage of every row/column.
 * RGA3 must bypass both scaler axes, including on the turned canvas. */
static void
check_bar_copies (TestConvert *test, FakeRga *fake, const ExpectedImage *out,
    gint sw, gint sh, gint pw, gint ph)
{
  gint dx = out->width - pw, dy = out->height - ph;
  gint gap = dx + dy, first = gap / 4 * 2, last = gap - first;
  gboolean turn = dx && first < 68, sides = dx && !turn;
  gint span = dx ? ph : pw, picture = dx ? pw : ph;
  gint canvas_w = turn ? out->height : out->width;
  gint canvas_h = turn ? out->width : out->height;
  g_autoptr (GstBuffer) input = new_nv12_buffer (TRUE, sw, sh,
      GST_ROUND_UP_16 (sw), GST_ROUND_UP_16 (sh));
  g_autoptr (GstBuffer) output = out->format == GST_VIDEO_FORMAT_BGRA ?
      new_bgra_buffer (out->width, out->height) :
      new_nv12_buffer (TRUE, out->width, out->height,
          GST_ROUND_UP_16 (out->width), GST_ROUND_UP_16 (out->height));
  g_autofree gchar *src = g_strdup_printf ("video/x-raw,format=NV12,"
      "width=%d,height=%d,colorimetry=bt709", sw, sh);
  g_autofree gchar *dst = g_strdup_printf ("video/x-raw,format=%s,"
      "width=%d,height=%d", gst_video_format_to_string (out->format),
      out->width, out->height);
  guint bars = (first != 0) + (last != 0);

  set_convert_caps (test->convert, src, dst);
  fake->job_count = 0;
  cache_transform (test, input, output);
  fail_unless_equals_int (fake->job_count, bars + 1 + turn);
  const GstMppRgaIm2dRequest *image = &fake->jobs[bars];
  fail_unless_equals_int (fake->keys[bars].operation, GST_MPP_RGA_OP_CONVERT);
  check_job (image, sides ? first : 0, sides ? 0 : first,
      sides ? picture : span, sides ? span : picture);
  for (guint i = 0; i < bars; i++) {
    const GstMppRgaIm2dRequest *bar = &fake->jobs[i];
    gint start = i || !first ? first + picture : 0;
    gint length = start ? last : first;
    gint pitch = GST_ROUND_UP_16 (sides ? last : span);
    gint rows = GST_ROUND_UP_16 (sides ? span : last);
    struct stat st;

    fail_unless_equals_int (fake->keys[i].operation, GST_MPP_RGA_OP_BAR);
    fail_if (fake->asynchronous[i]);
    check_job (bar, sides ? start : 0, sides ? 0 : start,
        sides ? length : span, sides ? span : length);
    fail_unless_equals_int (bar->dst_fd, image->dst_fd);
    fail_unless_equals_int (bar->dst_width, canvas_w);
    fail_unless_equals_int (bar->dst_height, canvas_h);
    fail_unless_equals_int (bar->src_format, image->dst_format);
    fail_unless_equals_int (bar->dst_format, image->dst_format);
    fail_unless_equals_int (bar->usage, 0);
    fail_unless_equals_int (bar->src_rect_width, bar->dst_rect_width);
    fail_unless_equals_int (bar->src_rect_height, bar->dst_rect_height);
    fail_unless_equals_int (fstat (bar->src_fd, &st), 0);
    fail_unless_equals_uint64 (st.st_size, out->format == GST_VIDEO_FORMAT_BGRA ?
        pitch * rows * 4 : pitch * rows * 3 / 2);
    fail_unless_equals_int (bar->src_wstride, pitch);
    fail_unless_equals_int (bar->src_hstride, rows);
  }
  if (turn) {
    const GstMppRgaIm2dRequest *finish = image + 1;
    fail_unless_equals_int (finish->src_fd, image->dst_fd);
    fail_unless_equals_int (finish->usage, IM_HAL_TRANSFORM_ROT_270);
    fail_unless_equals_int (finish->src_rect_width, canvas_w);
    fail_unless_equals_int (finish->src_rect_height, canvas_h);
    check_job (finish, 0, 0, out->width, out->height);
  }
  fail_unless_equals_int (fake->jobs[bars + turn].dst_fd, buffer_fd (output));
}

GST_START_TEST (test_fit_copies_every_bar_without_scaling)
{
  const gint spans[] = {68, 320, 514, 1080, 4096};
  const gint gaps[] = {0, 2, 4, 6, 90, 134, 136, 138, 1026, 1312, 4028};
  const GstVideoFormat formats[] = {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_BGRA};
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);

  fit_allocator (&test);
  configure_request_case (&test, 0);
  for (guint f = 0; f < G_N_ELEMENTS (formats); f++) {
    ExpectedImage out = {.format = formats[f], .width = 480, .height = 360};
    check_bar_copies (&test, &fake, &out, 1920, 1080, 480, 270);
    out.width = 1080;
    out.height = 1920;
    check_bar_copies (&test, &fake, &out, 1920, 1080, 1080, 608);
    out.width = 360;
    out.height = 640;
    check_bar_copies (&test, &fake, &out, 1920, 1080, 360, 202);
    out.width = out.height = 4096;
    check_bar_copies (&test, &fake, &out, 4096, 2, 4096, 2);
    for (guint s = 0; s < G_N_ELEMENTS (spans); s++) {
      for (guint g = 0; g < G_N_ELEMENTS (gaps); g++) {
        out.width = spans[s];
        out.height = 68 + gaps[g];
        check_bar_copies (&test, &fake, &out, spans[s], 68, spans[s], 68);
        out.width = 68 + gaps[g];
        out.height = spans[s];
        check_bar_copies (&test, &fake, &out, 68, spans[s], 68, spans[s]);
      }
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_direct_request_lists)
{
  const ExpectedJob horizontal[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,1080,656}, {0,0,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,1080,656}, {0,1264,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {16,8,1920,1080},
        {0,656,1080,608}, IM_HAL_TRANSFORM_FLIP_V, FALSE}
  };
  const ExpectedJob vertical[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,656,1080}, {0,0,656,1080}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,656,1080}, {1264,0,656,1080}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {16,8,1920,1080},
        {656,0,608,1080}, IM_HAL_TRANSFORM_ROT_90 | IM_HAL_TRANSFORM_FLIP_V, FALSE}
  };
  const ExpectedJob fill[] = {
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {16,8,1920,1080},
        {0,0,1920,1080}, IM_HAL_TRANSFORM_FLIP_V, FALSE}
  };
  for (guint i = 0; i < 3; i++) {
    FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    gint w = i ? 1920 : 1080, h = i ? 1080 : 1920;
    gint pitch = i ? 1920 : 1088, rows = i ? 1088 : 1920;
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 1936, 1088, 1936, 1088);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, w, h, pitch, rows);
    ExpectedImage images[] = {
      [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 1936, 1088, 1936, 1088},
      [TILE] = {-1, GST_VIDEO_FORMAT_NV12, i ? 656 : 1088, i ? 1088 : 656,
        i ? 656 : 1088, i ? 1088 : 656},
      [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, w, h, pitch, rows}
    };

    expect_tile (alloc, images[TILE].width, images[TILE].height);
    configure_request_case (&test, 0);
    g_object_set (test.convert, "crop-x", 16u, "crop-y", 8u, "vflip", TRUE,
        "rotation", i == 1 ? 90 : 0, NULL);
    set_convert_caps (test.convert,
        "video/x-raw,format=NV12,width=1936,height=1088,colorimetry=bt709",
        i ? "video/x-raw,format=NV12,width=1920,height=1080,colorimetry=bt709" :
        "video/x-raw,format=NV12,width=1080,height=1920,colorimetry=bt709");
    cache_transform (&test, in, out);
    fail_unless_equals_int (alloc->allocations, i == 2 ? 0 : 1);
    images[TILE].fd = alloc->tile_fd;
    check_request_list (&fake, images, i == 2 ? fill : i ? vertical : horizontal,
        i == 2 ? 1 : 3);
    guint64 fallback;
    g_object_get (test.convert, "csc-fallback-frames", &fallback, NULL);
    fail_unless_equals_uint64 (fallback, 0);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_reduce_only_picture_fence)
{
  for (guint bars = 0; bars <= 1; bars++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
      .unsignalled = TRUE};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 2160, 3840, 2160, 3840);
    g_autoptr (GstBuffer) out = bars ? new_nv12_buffer (TRUE, 640, 360, 640, 368) :
        new_nv12_buffer (TRUE, 180, 320, 192, 320);
    ExpectedImage images[] = {
      [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 2160, 3840, 2160, 3840},
      [REDUCED] = {-1, GST_VIDEO_FORMAT_NV12, 270, 480, 272, 480},
      [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, bars ? 640 : 180,
        bars ? 360 : 320, bars ? 640 : 192, bars ? 368 : 320}
    };
    const ExpectedJob jobs[] = {
      {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,218,360}, {0,0,218,360}, 0, FALSE},
      {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,220,360}, {420,0,220,360}, 0, FALSE},
      {GST_MPP_RGA_OP_REDUCE, CAMERA, REDUCED, {0,0,2160,3840},
          {0,0,270,480}, 0, FALSE},
      {GST_MPP_RGA_OP_CONVERT, REDUCED, OUTPUT, {0,0,270,480},
          {bars ? 218 : 0, 0, bars ? 202 : 180, bars ? 360 : 320}, 0, TRUE}
    };

    configure_request_case (&test, 1);
    set_convert_caps (test.convert,
        "video/x-raw,format=NV12,width=2160,height=3840,colorimetry=bt709",
        bars ? "video/x-raw,format=NV12,width=640,height=360,colorimetry=bt709" :
        "video/x-raw,format=NV12,width=180,height=320,colorimetry=bt709");
    cache_transform (&test, in, out);
    fail_unless_equals_int (alloc->allocations, 1 + bars);
    if (bars)
      images[TILE] = (ExpectedImage) {alloc->allocated_fd[0],
        GST_VIDEO_FORMAT_NV12, 224, 368, 224, 368};
    images[REDUCED].fd = alloc->allocated_fd[bars];
    check_request_list (&fake, images, jobs + (bars ? 0 : 2), bars ? 4 : 2);
    check_pending_images (&test, &fake, images);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_rotated_canvas_requests_and_sizes)
{
  const struct {
    gint side, width, pitch, rows, left, right, source_height;
    gboolean reduce;
  } geometry[] = {
    {320, 452, 320, 464, 66, 66, 80, FALSE},
    {322, 388, 336, 400, 32, 34, 48, FALSE},
    {320, 386, 320, 400, 32, 34, 48, TRUE}
  };
  const struct {
    gboolean horizontal, vertical;
    gint rotated;
  } flips[] = {
    {FALSE, TRUE, IM_HAL_TRANSFORM_FLIP_H},
    {TRUE, FALSE, IM_HAL_TRANSFORM_FLIP_V},
    {TRUE, TRUE, IM_HAL_TRANSFORM_FLIP_H_V},
    {FALSE, FALSE, 0}
  };
  const gint turns[] = {IM_HAL_TRANSFORM_ROT_90, IM_HAL_TRANSFORM_ROT_180,
    IM_HAL_TRANSFORM_ROT_270, 0};

  for (guint i = 0; i < G_N_ELEMENTS (geometry); i++) {
    gint side = geometry[i].side, width = geometry[i].width;
    gint pitch = geometry[i].pitch, rows = geometry[i].rows;
    gint left = geometry[i].left, right = geometry[i].right;
    gboolean reduce = geometry[i].reduce;
    gint src = reduce ? 2880 : side, input_pitch = reduce ? 2880 : pitch;
    gint picture = reduce ? 360 : side;
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, src, src, input_pitch, src);
    g_autofree gchar *input_caps = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d,colorimetry=bt709", src, src);

    for (guint bgra = 0; bgra <= 1; bgra++) {
      GstVideoFormat fmt = bgra ? GST_VIDEO_FORMAT_BGRA : GST_VIDEO_FORMAT_NV12;
      gsize offsets[GST_VIDEO_MAX_PLANES] = {0};
      gint strides[GST_VIDEO_MAX_PLANES] = {rows * 4};
      g_autoptr (GstBuffer) out = bgra ?
          new_video_buffer (TRUE, fmt, width, side, 1, offsets, strides,
              strides[0] * side) : new_nv12_buffer (TRUE, width, side, rows, pitch);
      g_autofree gchar *output_caps = g_strdup_printf ("video/x-raw,format=%s,"
          "width=%d,height=%d,colorimetry=%s", bgra ? "BGRA" : "NV12",
          width, side, bgra ? "sRGB" : "bt709");

      /* Cross every rotation with every flip on the 66-pixel boundary.
       * The other layouts vary padding and intermediate ownership. */
      guint variants = i == 0 ? G_N_ELEMENTS (turns) * G_N_ELEMENTS (flips) :
          G_N_ELEMENTS (flips);
      for (guint variant = 0; variant < variants; variant++) {
        FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
          .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
          .unsignalled = TRUE};
        TestConvert test = test_convert_new (&fake);
        TestDmaAllocator *alloc = fit_allocator (&test);
        guint f = variant % G_N_ELEMENTS (flips);
        guint turn = variant / G_N_ELEMENTS (flips);
        ExpectedImage images[] = {
          [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, src, src, input_pitch, src},
          [OUTPUT] = {buffer_fd (out), fmt, width, side, rows, bgra ? side : pitch}
        };
        ExpectedJob jobs[5] = {
          {GST_MPP_RGA_OP_BAR, TILE, CANVAS, {0,0,side,left},
              {0,0,side,left}, 0, FALSE},
          {GST_MPP_RGA_OP_BAR, TILE, CANVAS, {0,0,side,right},
              {0,side + left,side,right}, 0, FALSE}
        };
        guint n = 2;

        configure_request_case (&test, 1);
        g_object_set (test.convert, "rotation", turn * 90, "hflip",
            flips[f].horizontal, "vflip", flips[f].vertical, NULL);
        set_convert_caps (test.convert, input_caps, output_caps);
        cache_transform (&test, in, out);
        fail_unless_equals_int (alloc->allocations, 2 + reduce);
        images[TILE] = (ExpectedImage) {alloc->allocated_fd[0], fmt, pitch,
          geometry[i].source_height, pitch, geometry[i].source_height};
        images[CANVAS] = (ExpectedImage) {alloc->allocated_fd[1], fmt, side,
          width, pitch, rows};
        if (reduce) {
          images[REDUCED] = (ExpectedImage) {alloc->allocated_fd[2],
            GST_VIDEO_FORMAT_NV12, 360, 360, 368, 368};
          jobs[n++] = (ExpectedJob) {GST_MPP_RGA_OP_REDUCE, CAMERA, REDUCED,
            {0,0,2880,2880}, {0,0,360,360}, 0, FALSE};
        }
        jobs[n++] = (ExpectedJob) {GST_MPP_RGA_OP_CONVERT,
          reduce ? REDUCED : CAMERA, CANVAS, {0,0,picture,picture},
          {0,left,side,side}, turns[turn] | flips[f].rotated, FALSE};
        jobs[n++] = (ExpectedJob) {GST_MPP_RGA_OP_ROTATE_CANVAS, CANVAS, OUTPUT,
          {0,0,side,width}, {0,0,width,side}, IM_HAL_TRANSFORM_ROT_270, TRUE};
        check_request_list (&fake, images, jobs, n);
        check_pending_images (&test, &fake, images);
        test_convert_clear (&test);
      }
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_anamorphic_mixed_scale)
{
  /* PAR maps either extreme raster to the canvas. One axis needs a
   * reduction pass; the other must not be enlarged by that pass. */
  const struct {
    gint sw, sh, w, h;
  } cases[] = {
    {68, 2562, 320, 320}, {2562, 68, 320, 320},
    {68, 2562, 640, 320}, {2562, 68, 320, 640},
    {68, 2562, 560, 320}, {2562, 68, 320, 560},
    {4608, 544, 68, 68}, {544, 4608, 68, 68}
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);

  fit_allocator (&test);
  g_object_set (base, "fit", TRUE, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    gint sw = cases[i].sw, sh = cases[i].sh, w = cases[i].w, h = cases[i].h;
    g_autofree gchar *src = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d,pixel-aspect-ratio=%d/%d", sw, sh, w * sh, h * sw);
    g_autofree gchar *dst = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d", w, h);
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, sw, sh,
        GST_ROUND_UP_16 (sw), sh);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, w, h, GST_ROUND_UP_16 (w), h);
    GstFlowReturn flow;

    set_convert_caps (test.convert, src, dst);
    fake.job_count = 0;
    flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, in, out);
    if (w != 320 || h != 320) {
      fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
      fail_unless_equals_int (fake.job_count, 0);
    } else {
      fail_unless_equals_int (flow, GST_FLOW_OK);
      fail_unless_equals_int (fake.job_count, 2);
      check_job (fake.jobs, 0, 0, sw == 68 ? 68 : 322, sh == 68 ? 68 : 322);
      check_job (fake.jobs + 1, 0, 0, 320, 320);
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_rotated_reduction_minimum_pitch)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 68, 2560, 80, 2560);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 256, 128, 256, 128);
  /* A rotated 256x64 picture needs the first pass to keep a legal
   * 68-pixel source width even though the final height is only 64. */
  const ExpectedJob jobs[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,256,32}, {0,0,256,32}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,256,32}, {0,96,256,32}, 0, FALSE},
    {GST_MPP_RGA_OP_REDUCE, CAMERA, REDUCED, {0,0,68,2560}, {0,0,68,320}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, REDUCED, OUTPUT, {0,0,68,320}, {0,32,256,64},
        IM_HAL_TRANSFORM_ROT_90, FALSE}
  };
  ExpectedImage images[] = {
    [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 68, 2560, 80, 2560},
    [TILE] = {-1, GST_VIDEO_FORMAT_NV12, 256, 32, 256, 32},
    [REDUCED] = {-1, GST_VIDEO_FORMAT_NV12, 68, 320, 80, 320},
    [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, 256, 128, 256, 128}
  };

  configure_request_case (&test, 0);
  g_object_set (test.convert, "rotation", 90, NULL);
  set_convert_caps (test.convert, "video/x-raw,format=NV12,width=68,height=2560,"
      "pixel-aspect-ratio=160/17,colorimetry=bt709",
      "video/x-raw,format=NV12,width=256,height=128,colorimetry=bt709");
  cache_transform (&test, in, out);
  fail_unless_equals_int (alloc->allocations, 2);
  images[TILE].fd = alloc->allocated_fd[0];
  images[REDUCED].fd = alloc->allocated_fd[1];
  check_request_list (&fake, images, jobs, G_N_ELEMENTS (jobs));
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_reduction_crops_once_and_converts_on_the_rgb_leg)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstMppRgaIm2dRequest *reduce = fake.jobs + 2, *picture = fake.jobs + 3;
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
  gint input_stride[GST_VIDEO_MAX_PLANES] = { 2160 * 4 };
  gint output_stride[GST_VIDEO_MAX_PLANES] = { 640 * 4 };

  expect_tile (allocator, 220, 360);
  g_object_set (test.convert, "fit", TRUE, "crop-y", 8u, NULL);
  for (guint rgb_in = 0; rgb_in <= 1; rgb_in++) {
    g_autoptr (GstBuffer) in = rgb_in ?
        new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA, 2160, 3848, 1,
            offsets, input_stride, 2160 * 3848 * 4) :
        new_nv12_buffer (TRUE, 2160, 3848, 2160, 3848);
    g_autoptr (GstBuffer) out = rgb_in ?
        new_nv12_buffer (TRUE, 640, 360, 640, 368) :
        new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA, 640, 360, 1,
            offsets, output_stride, 640 * 360 * 4);

    set_convert_caps (test.convert, rgb_in ?
        "video/x-raw,format=BGRA,width=2160,height=3848,colorimetry=sRGB" :
        "video/x-raw,format=NV12,width=2160,height=3848,colorimetry=bt709",
        rgb_in ? "video/x-raw,format=NV12,width=640,height=360,colorimetry=bt709" :
        "video/x-raw,format=BGRA,width=640,height=360,colorimetry=sRGB");
    fake.job_count = 0;
    cache_transform (&test, in, out);
    fail_unless_equals_int (fake.job_count, 4);
    check_bar_source (fake.jobs, allocator);
    check_bar_source (fake.jobs + 1, allocator);
    check_job (reduce, 0, 0, 270, 480);
    check_job (picture, 218, 0, 202, 360);
    fail_unless_equals_int (reduce->src_y, 8);
    fail_unless_equals_int (reduce->src_rect_height, 3840);
    fail_unless_equals_int (picture->src_y, 0);
    fail_unless_equals_int (reduce->dst_color_space_mode,
        rgb_in ? IM_RGB_TO_YUV_BT709_LIMIT : IM_COLOR_SPACE_DEFAULT);
    fail_unless_equals_int (picture->dst_color_space_mode,
        rgb_in ? IM_COLOR_SPACE_DEFAULT : IM_YUV_TO_RGB_BT709_LIMIT);
    fail_unless_equals_int (reduce->colorspace_out.matrix, GST_VIDEO_COLOR_MATRIX_BT709);
    fail_unless (gst_video_colorimetry_is_equal (&reduce->colorspace_out,
            &picture->colorspace_in));
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_thin_sides_and_intermediate_survive_quarantine)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .unsignalled = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstMppRgaIm2dRequest *jobs = fake.jobs;
  guint64 signal = 1;
  gint canvas, intermediate;

  TestDmaAllocator *allocator = fit_allocator (&test);
  expect_tile (allocator, 320, 34);
  g_object_set (base, "fit", TRUE, "async-depth", 1, "rotation", 270,
      "hflip", TRUE, "crop-x", 16u, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 2896, 2880, 386, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 4);
  fail_unless_equals_int (fake.process_async_calls, 1);
  check_bar_source (jobs, allocator);
  check_bar_source (jobs + 1, allocator);
  check_job (jobs, 0, 0, 320, 32);
  check_job (jobs + 1, 0, 352, 320, 34);
  check_job (jobs + 2, 0, 0, 360, 360);
  check_job (jobs + 3, 0, 32, 320, 320);
  check_job (jobs + 4, 0, 0, 386, 320);
  fail_unless_equals_int (jobs[2].src_x, 16);
  fail_unless_equals_int (jobs[2].usage, 0);
  fail_unless_equals_int (jobs[3].usage, IM_HAL_TRANSFORM_FLIP_V);
  fail_unless_equals_int (jobs[4].usage, IM_HAL_TRANSFORM_ROT_270);
  canvas = jobs[4].src_fd;
  intermediate = jobs[2].dst_fd;
  fail_unless_equals_int (jobs[3].src_fd, intermediate);
  fail_unless_equals_int (jobs[0].dst_fd, canvas);
  fail_unless_equals_int (jobs[1].dst_fd, canvas);
  fail_unless_equals_int (jobs[3].dst_fd, canvas);
  fail_unless (canvas != jobs[4].dst_fd && canvas != intermediate);
  /* The UV plane follows padded Y rows, not the visible 360 or 386.
   * All three writers must address the same canvas as the final reader. */
  check_nv12_scratch (jobs + 2, jobs + 3, 360, 360, 368, 368, 135424);
  check_nv12_scratch (jobs, jobs + 4, 320, 386, 320, 400, 128000);
  check_nv12_scratch (jobs + 1, jobs + 4, 320, 386, 320, 400, 128000);
  check_nv12_scratch (jobs + 3, jobs + 4, 320, 386, 320, 400, 128000);
  klass->sink_event (base, gst_event_new_flush_start ());
  klass->sink_event (base, gst_event_new_flush_stop (TRUE));
  fail_unless (fcntl (canvas, F_GETFD) >= 0 && fcntl (intermediate, F_GETFD) >= 0);
  fail_unless_equals_int (write (fake.fences[0], &signal, sizeof signal),
      sizeof signal);
  fail_unless (klass->stop (base));
  fail_unless (fcntl (canvas, F_GETFD) == -1 && errno == EBADF);
  fail_unless (fcntl (intermediate, F_GETFD) == -1 && errno == EBADF);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_flush_while_planning_or_before_async)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);

  g_object_set (base, "fit", TRUE, "async-depth", 1, NULL);
  fake.flush_target = base;
  allocator->flush_on_alloc = base;
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 640, 320),
      GST_FLOW_FLUSHING);
  fail_unless_equals_int (fake.job_count, 0);
  fake.flush_before_async = TRUE;
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 640, 320),
      GST_FLOW_FLUSHING);
  fail_unless_equals_int (fake.job_count, 2);
  fail_unless_equals_int (fake.process_async_calls, 0);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_flush_at_last_bar_and_picture)
{
  for (guint depth = 0; depth <= 1; depth++) {
    /* Flush on return from the first bar (before the second), inside the
     * second, then inside the picture itself. A full pair leaves flushing
     * false, so only the generation can prevent stale publication. */
    for (guint job = 1; job <= 3; job++) {
      FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
        .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
      TestConvert test = test_convert_new (&fake);
      TestDmaAllocator *allocator = fit_allocator (&test);
      GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
      GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
      g_autoptr (GstBus) bus = gst_bus_new ();
      GstBuffer *in = new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
      GstBuffer *out = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
      gint destroyed = 0;
      guint async_jobs = depth && job == 3;

      gst_mini_object_weak_ref (GST_MINI_OBJECT (in),
          escaped_buffer_destroyed, &destroyed);
      gst_mini_object_weak_ref (GST_MINI_OBJECT (out),
          escaped_buffer_destroyed, &destroyed);
      expect_tile (allocator, 1080, 656);
      fake.flush_target = base;
      fake.flush_job = job;
      gst_element_set_bus (GST_ELEMENT (base), bus);
      g_object_set (base, "fit", TRUE, "async-depth", depth, NULL);
      set_convert_caps (test.convert,
          "video/x-raw,format=NV12,width=1920,height=1080",
          "video/x-raw,format=NV12,width=1080,height=1920");
      fail_unless_equals_int (klass->transform (base, in, out), GST_FLOW_FLUSHING);
      fail_unless_equals_int (fake.job_count, job);
      fail_unless_equals_int (fake.process_calls, job - async_jobs);
      fail_unless_equals_int (fake.process_async_calls, async_jobs);
      check_bar_source (fake.jobs, allocator);
      check_job (fake.jobs, 0, 0, 1080, 656);
      if (job >= 2) {
        check_bar_source (fake.jobs + 1, allocator);
        check_job (fake.jobs + 1, 0, 1264, 1080, 656);
      }
      if (job == 3)
        check_job (fake.jobs + 2, 0, 656, 1080, 608);
      gst_buffer_unref (in);
      gst_buffer_unref (out);
      fail_unless (klass->stop (base));
      fail_unless_equals_int (g_atomic_int_get (&destroyed), 2);
      fail_unless_fences_closed (&fake);
      fail_unless (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR) == NULL);
      gst_element_set_bus (GST_ELEMENT (base), NULL);
      fail_unless (fcntl (allocator->tile_fd, F_GETFD) == -1 && errno == EBADF);
      g_print ("FLUSH depth=%u jobs=%u async=%u released=%d\n",
          depth, job, async_jobs, destroyed);
      test_convert_clear (&test);
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_flush_between_jobs)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  guint i;

  fit_allocator (&test);
  fake.flush_target = GST_BASE_TRANSFORM (test.convert);
  g_object_set (test.convert, "fit", TRUE, "async-depth", 1, NULL);
  for (i = 1; i <= 4; i++) {
    fake.flush_job = i;
    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320),
        GST_FLOW_FLUSHING);
    fail_unless_equals_int (fake.job_count, i);
    fail_unless_equals_int (fake.process_async_calls, 0);
    fail_unless (fcntl (fake.jobs[0].dst_fd, F_GETFD) == -1 && errno == EBADF);
    if (i >= 3)
      fail_unless (fcntl (fake.jobs[2].dst_fd, F_GETFD) == -1 && errno == EBADF);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_failure_stops_publication_and_isolates_picture)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstHarness *h;
  guint64 dropped;
  guint i;
  const guint faults[] = {4, 2, 3, 4, 5};
  const guint picture_failures[] = {1, 1, 1, 2, 0};
  const GstMppRgaOperation failed_op[] = { GST_MPP_RGA_OP_CONVERT,
    GST_MPP_RGA_OP_BAR, GST_MPP_RGA_OP_REDUCE, GST_MPP_RGA_OP_CONVERT,
    GST_MPP_RGA_OP_ROTATE_CANVAS };
  TestDmaAllocator *allocator = fit_allocator (&test);

  gst_object_ref_sink (test.convert);
  g_object_set (test.convert, "fit", TRUE, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (allocator), NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=2880,height=2880,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=384,height=320,framerate=30/1");
  for (i = 0; i < G_N_ELEMENTS (faults); i++) {
    fake.job_count = 0;
    fake.fail_job = faults[i];
    fail_unless_equals_int (gst_harness_push (h,
            new_nv12_buffer (TRUE, 2880, 2880, 2880, 2880)), GST_FLOW_ERROR);
    fail_unless_equals_int (fake.job_count, faults[i]);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
    fail_unless_equals_uint64 (dropped, i + 1);
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
        picture_failures[i]);
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            failed_op[i], GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
        i == 3 ? 2 : 1);
    g_print ("FAILED %s job %u: dropped=%" G_GUINT64_FORMAT
        " queued=0 picture failures=%u\n",
        gst_mpp_rga_operation_name (failed_op[i]), faults[i], dropped,
        picture_failures[i]);
  }
  /* A failed synchronous prefix at depth one must not lose the previous
   * good frame, or leave the ready slot occupied for the next input. */
  fake.async_supported = TRUE;
  fake.async_result = IM_STATUS_SUCCESS;
  g_object_set (test.convert, "async-depth", 1, NULL);
  for (i = 0; i < 3; i++) {
    GstBuffer *in = new_nv12_buffer (TRUE, 2880, 2880, 2880, 2880);

    GST_BUFFER_PTS (in) = i * GST_SECOND;
    fake.job_count = 0;
    fake.fail_job = i == 1 ? 1 : 0;
    fail_unless_equals_int (gst_harness_push (h, in),
        i == 1 ? GST_FLOW_ERROR : GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), i == 2);
  }
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 2);
  for (i = 0; i < 2; i++) {
    GstBuffer *out = gst_harness_pull (h);

    fail_unless_equals_uint64 (GST_BUFFER_PTS (out), 2 * i * GST_SECOND);
    gst_buffer_unref (out);
  }
  fail_unless_equals_int (fake.process_async_calls, 2);
  fail_unless_fences_closed (&fake);
  gst_harness_teardown (h);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_bgra_pitch_before_any_bar)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  const gint pitches[] = { 606, 608, 612 };

  expect_tile (allocator, 144, 320);
  g_object_set (base, "fit", TRUE, NULL);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=320,height=320,colorimetry=bt709",
      "video/x-raw,format=BGRA,width=606,height=320,colorimetry=sRGB");
  for (guint i = 0; i < G_N_ELEMENTS (pitches); i++) {
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
    gint strides[GST_VIDEO_MAX_PLANES] = { 4 * pitches[i] };
    g_autoptr (GstBuffer) out = new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA,
        606, 320, 1, offsets, strides, strides[0] * 320);
    GstFlowReturn flow;

    fake.job_count = 0;
    flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, in, out);
    if (pitches[i] == 606) {
      fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
      fail_unless_equals_int (fake.process_calls, 0);
      fail_unless_equals_int (fake.process_async_calls, 0);
    } else {
      fail_unless_equals_int (flow, GST_FLOW_OK);
      fail_unless_equals_int (fake.job_count, 3);
      check_bar_source (fake.jobs, allocator);
      check_bar_source (fake.jobs + 1, allocator);
      check_job (fake.jobs, 0, 0, 142, 320);
      check_job (fake.jobs + 1, 462, 0, 144, 320);
      check_job (fake.jobs + 2, 142, 0, 320, 320);
      for (guint j = 0; j < 3; j++)
        fail_unless_equals_int (fake.jobs[j].dst_wstride, pitches[i]);
    }
    g_print ("BGRA width=606 pitch=%d flow=%d jobs=%u\n",
        pitches[i], flow, fake.job_count);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_reuses_only_matching_imports_and_counts_csc_once)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = cache_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 640, 320, 640, 320);
  g_autoptr (GstBuffer) thin = new_nv12_buffer (TRUE, 386, 320, 400, 320);
  guint src_handle = 0, dst_handle = 0;
  guint64 count;

  expect_tile (allocator, 160, 320);
  g_object_set (test.convert, "fit", TRUE, NULL);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=320,height=320,colorimetry=bt709",
      "video/x-raw,format=NV12,width=640,height=320,colorimetry=bt601");
  for (guint i = 0; i < 3; i++) {
    fake.job_count = 0;
    g_object_set (test.convert, "async-depth", i == 1, NULL);
    cache_transform (&test, in, out);
    fail_unless_equals_int (fake.job_count, 3);
    check_bar_source (fake.jobs, allocator);
    check_bar_source (fake.jobs + 1, allocator);
    if (!i) {
      src_handle = fake.last_request.src_handle;
      dst_handle = fake.last_request.dst_handle;
      fail_unless (src_handle && dst_handle);
    }
    fail_unless_equals_int (fake.last_request.src_handle, src_handle);
    fail_unless_equals_int (fake.last_request.dst_handle, dst_handle);
    if (i == 1)
      inject_flush_pair (GST_BASE_TRANSFORM (test.convert));
    g_object_get (test.convert, "csc-fallback-frames", &count, NULL);
    fail_unless_equals_uint64 (count, i + 1);
  }
  fail_unless_fences_closed (&fake);
  /* Here the picture is synchronous and the last job is a same-format
   * rotation. It must read the scratch FD, not a cached camera handle. */
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=320,height=320,colorimetry=bt709",
      "video/x-raw,format=NV12,width=386,height=320,colorimetry=bt601");
  fake.job_count = 0;
  cache_transform (&test, in, thin);
  fail_unless_equals_int (fake.job_count, 4);
  fail_unless (fake.jobs[2].csc_fallback);
  fail_if (fake.jobs[3].csc_fallback);
  fail_unless_equals_int (fake.jobs[3].src_handle, 0);
  fail_unless_equals_int (fake.jobs[3].dst_handle, 0);
  fail_unless_equals_int (fake.jobs[3].src_fd, fake.jobs[2].dst_fd);
  g_object_get (test.convert, "csc-fallback-frames", &count, NULL);
  fail_unless_equals_uint64 (count, 4);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
}
GST_END_TEST;

GST_START_TEST (test_fit_off_preserves_ready_frame_on_async_error)
{
  FakeRga fake = {.available = TRUE, .async_supported = TRUE,
    .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstHarness *h;
  GstBuffer *ready = NULL;
  GstBuffer *previous = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  const gchar *caps = "video/x-raw(memory:DMABuf),format=NV12,width=320,"
      "height=320,framerate=30/1";

  gst_object_ref_sink (test.convert);
  g_object_set (base, "fit", FALSE, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (base), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
  gst_harness_set_caps_str (h, caps, caps);
  GST_BUFFER_PTS (previous) = GST_SECOND;
  fail_unless_equals_int (gst_harness_push (h, previous), GST_FLOW_OK);
  fake.async_result = IM_STATUS_FAILED;
  fail_unless_equals_int (gst_harness_push (h,
          new_nv12_buffer (TRUE, 320, 320, 320, 320)), GST_FLOW_ERROR);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->generate_output (
          base, &ready), GST_FLOW_OK);
  fail_unless (ready != NULL);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (ready), GST_SECOND);
  gst_buffer_unref (ready);
  gst_harness_teardown (h);
  test_convert_clear (&test);
  fail_unless_fences_closed (&fake);
}
GST_END_TEST;

/* Depth one over identical DMA-BUF caps. The output pool is built on the
 * test allocator, so a test can make it refuse a buffer. */
static GstHarness *
refusal_harness (TestConvert * test, TestDmaAllocator * alloc, gboolean fit)
{
  const gchar *caps = "video/x-raw(memory:DMABuf),format=NV12,width=320,"
      "height=320,framerate=30/1";
  GstHarness *h;

  gst_object_ref_sink (test->convert);
  g_object_set (test->convert, "fit", fit, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test->convert), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
  gst_harness_set_caps_str (h, caps, caps);
  return h;
}

static GstFlowReturn
push_second (GstHarness * h, guint second, GstBuffer ** kept)
{
  GstBuffer *in = new_nv12_buffer (TRUE, 320, 320, 320, 320);

  GST_BUFFER_PTS (in) = second * GST_SECOND;
  if (kept)
    *kept = gst_buffer_ref (in);
  return gst_harness_push (h, in);
}

/* Take every free output buffer, then refuse the pool's size, so the next
 * input cannot get an output until recover_output(). */
static guint
refuse_output (GstHarness * h, TestDmaAllocator * alloc, GstBuffer ** held)
{
  GstBufferPoolAcquireParams params = {
    .flags = GST_BUFFER_POOL_ACQUIRE_FLAG_DONTWAIT };
  GstBufferPool *pool =
      gst_base_transform_get_buffer_pool (GST_BASE_TRANSFORM (h->element));
  GstStructure *config;
  GstFlowReturn flow;
  guint size, n = 0;

  fail_unless (pool != NULL);
  config = gst_buffer_pool_get_config (pool);
  fail_unless (gst_buffer_pool_config_get_params (config, NULL, &size, NULL,
          NULL));
  gst_structure_free (config);
  alloc->refuse_size = size;
  while ((flow = gst_buffer_pool_acquire_buffer (pool, &held[n], &params)) ==
      GST_FLOW_OK)
    fail_unless (++n < 2);
  fail_unless_equals_int (flow, GST_FLOW_ERROR);
  gst_object_unref (pool);
  return n;
}

static void
recover_output (TestDmaAllocator * alloc, GstBuffer ** held, guint n)
{
  alloc->refuse_size = 0;
  for (guint i = 0; i < n; i++)
    gst_buffer_unref (held[i]);
}

static void
pull_seconds (GstHarness * h, const guint * seconds, guint n)
{
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), n);
  for (guint i = 0; i < n; i++) {
    GstBuffer *out = gst_harness_pull (h);

    fail_unless_equals_uint64 (GST_BUFFER_PTS (out), seconds[i] * GST_SECOND);
    gst_buffer_unref (out);
  }
}

GST_START_TEST (test_fit_output_pool_refusal)
{
  /* Downstream holds output 0 and frame 1 waits, so input 2 needs a new
   * pool buffer and is refused. Frame 1 must come out once the pool
   * recovers, ahead of input 3. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    const guint order[] = { 0, 1, 3 };

    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
    fail_unless_equals_int (push_second (h, 1, &waiting), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    fail_unless_equals_int (refuse_output (h, alloc, held), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_ERROR);
    fail_unless_equals_int (fake.process_async_calls, 2);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 2);
    recover_output (alloc, held, 0);
    fail_unless_equals_int (push_second (h, 3, NULL), GST_FLOW_OK);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 3);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_on_first_frame)
{
  /* Nothing waits yet: the pool cannot even fill its first buffers. The
   * refused frame must leave both slots free for the frames after it. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBufferPool *pool;
    GstStructure *config;
    guint size;
    const guint order[] = { 1, 2 };

    alloc->refuse_size = 320 * 320 * 3 / 2;
    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_ERROR);
    fail_unless_equals_int (fake.job_count, 0);
    fail_unless_equals_int (fake.fences_handed_out, 0);
    pool = gst_base_transform_get_buffer_pool (GST_BASE_TRANSFORM (h->element));
    fail_unless (pool != NULL);
    fail_if (gst_buffer_pool_is_active (pool));
    config = gst_buffer_pool_get_config (pool);
    fail_unless (gst_buffer_pool_config_get_params (config, NULL, &size, NULL,
            NULL));
    fail_unless_equals_int (size, alloc->refuse_size);
    gst_structure_free (config);
    gst_object_unref (pool);
    alloc->refuse_size = 0;
    fail_unless_equals_int (push_second (h, 1, NULL), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_OK);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_during_flush)
{
  /* A flush pair runs inside the refused allocation. The flush owns the
   * waiting frame and releases it; nothing may bring it back. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    GstSegment segment;
    const guint order[] = { 2 };
    guint n;

    fail_unless_equals_int (push_second (h, 0, &waiting), GST_FLOW_OK);
    n = refuse_output (h, alloc, held);
    fail_unless_equals_int (n, 1);
    alloc->flush_on_alloc = GST_BASE_TRANSFORM (h->element);
    fail_unless_equals_int (push_second (h, 1, NULL), GST_FLOW_ERROR);
    fail_unless (alloc->flush_on_alloc == NULL);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    recover_output (alloc, held, n);
    gst_segment_init (&segment, GST_FORMAT_TIME);
    fail_unless (gst_harness_push_event (h, gst_event_new_segment (&segment)));
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_twice)
{
  /* The spare buffer is held, so inputs 1 and 2 are both refused while
   * frame 0 waits. Frame 0 must survive both and lead after recovery. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    const guint order[] = { 0, 3 };
    guint n;

    fail_unless_equals_int (push_second (h, 0, &waiting), GST_FLOW_OK);
    n = refuse_output (h, alloc, held);
    fail_unless_equals_int (n, 1);
    for (guint i = 1; i <= 2; i++) {
      fail_unless_equals_int (push_second (h, i, NULL), GST_FLOW_ERROR);
      fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
      fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 2);
    }
    fail_unless_equals_int (fake.process_async_calls, 1);
    recover_output (alloc, held, n);
    fail_unless_equals_int (push_second (h, 3, NULL), GST_FLOW_OK);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_then_eos)
{
  /* End of stream follows the refusal while the pool is still refusing.
   * The waiting frame needs no new buffer and must still come out. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    const guint order[] = { 0, 1 };

    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
    fail_unless_equals_int (push_second (h, 1, &waiting), GST_FLOW_OK);
    fail_unless_equals_int (refuse_output (h, alloc, held), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_ERROR);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 2);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    recover_output (alloc, held, 0);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_fault_charges_only_submitted_operation)
{
  const GstMppRgaOperation types[] = {GST_MPP_RGA_OP_BAR,
    GST_MPP_RGA_OP_REDUCE, GST_MPP_RGA_OP_CONVERT, GST_MPP_RGA_OP_ROTATE_CANVAS};
  const struct {
    guint width, height, output, job;
    GstMppRgaOperation failed;
    gboolean last;
  } cases[] = {
    {320, 320, 452, 1, GST_MPP_RGA_OP_BAR, FALSE},
    {320, 320, 452, 2, GST_MPP_RGA_OP_BAR, FALSE},
    {2880, 2880, 452, 3, GST_MPP_RGA_OP_REDUCE, FALSE},
    {2880, 2880, 452, 4, GST_MPP_RGA_OP_CONVERT, FALSE},
    {320, 320, 640, 3, GST_MPP_RGA_OP_CONVERT, TRUE},
    {320, 320, 452, 4, GST_MPP_RGA_OP_ROTATE_CANVAS, TRUE}
  };

  /* Distinct operation identifiers must stay distinguishable in backend
   * diagnostics. Neither English sentences nor particular names matter. */
  for (guint i = 0; i < G_N_ELEMENTS (types); i++) {
    const gchar *name = gst_mpp_rga_operation_name (types[i]);
    fail_if (g_strcmp0 (name, gst_mpp_rga_operation_name ((GstMppRgaOperation) -1)) == 0);
    for (guint j = 0; j < i; j++)
      fail_if (g_strcmp0 (name, gst_mpp_rga_operation_name (types[j])) == 0);
  }
  for (guint depth = 0; depth <= 1; depth++) {
    for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
      gboolean async = depth && cases[i].last;
      FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
        .async_supported = TRUE, .async_result = IM_STATUS_FAILED,
        .fail_job = cases[i].job};
      TestConvert test = test_convert_new (&fake);
      guint64 dropped;

      fit_allocator (&test);
      configure_request_case (&test, depth);
      fail_unless_equals_int (fit_nv12 (&test, cases[i].width, cases[i].height,
              cases[i].output, 320), GST_FLOW_ERROR);
      fail_unless_equals_int (fake.process_calls, cases[i].job - async);
      fail_unless_equals_int (fake.process_async_calls, async);
      g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
      fail_unless_equals_uint64 (dropped, 1);
      for (guint k = 0; k < G_N_ELEMENTS (types); k++)
        fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
                types[k], GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
            types[k] == cases[i].failed);
      fail_unless_equals_int (fake.keys[cases[i].job - 1].operation, cases[i].failed);
      test_convert_clear (&test);
      fail_unless_fences_closed (&fake);
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_picture_demotion_despite_successful_bars)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .fail_job = 3};
  TestConvert test = test_convert_new (&fake);
  g_autoptr (GstBus) bus = gst_bus_new ();

  fit_allocator (&test);
  gst_element_set_bus (GST_ELEMENT (test.convert), bus);
  g_object_set (test.convert, "fit", TRUE, NULL);
  for (guint i = 0; i <= GST_MPP_RGA_DEMOTION_THRESHOLD; i++) {
    gboolean demoted = i == GST_MPP_RGA_DEMOTION_THRESHOLD;
    g_autoptr (GstMessage) message = NULL;
    g_autoptr (GError) error = NULL;

    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 320, 320, 640, 320),
        demoted ? GST_FLOW_NOT_NEGOTIATED : GST_FLOW_ERROR);
    fail_unless_equals_int (fake.job_count, demoted ? 2 : 3);
    message = pop_error (bus);
    gst_message_parse_error (message, &error, NULL);
    fail_unless (g_error_matches (error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION));
    /* The ninth picture is refused before submission. It cannot charge
     * another failure or disturb the healthy bar tuple. */
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
        demoted ? GST_MPP_RGA_DEMOTION_THRESHOLD : i + 1);
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            GST_MPP_RGA_OP_BAR, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12), 0);
  }
  gst_element_set_bus (GST_ELEMENT (test.convert), NULL);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_zero_is_a_valid_dma_fd)
{
  /* Give fd 0 to each private surface in turn. Preserve the runner's
   * stdin across each case, including when running without Check forks. */
  gint saved = fcntl (STDIN_FILENO, F_DUPFD_CLOEXEC, 3);

  fail_unless (saved >= 0 || errno == EBADF);
  if (saved < 0)
    fail_unless_equals_int (open ("/dev/null", O_RDONLY), 0);
  for (guint which = 1; which <= 3; which++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);

    alloc->zero_fd_at = which;
    configure_request_case (&test, 0);
    fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320), GST_FLOW_OK);
    fail_unless_equals_int (fake.job_count, 5);
    fail_unless_equals_int (alloc->allocated_fd[which - 1], 0);
    fail_unless_equals_int (fake.jobs[which == 1 ? 0 : which == 2 ? 4 : 3].src_fd, 0);
    test_convert_clear (&test);
    fail_unless_equals_int (open ("/dev/null", O_RDONLY), 0);
  }
  if (saved >= 0) {
    fail_unless_equals_int (dup2 (saved, STDIN_FILENO), STDIN_FILENO);
    close (saved);
  } else {
    close (STDIN_FILENO);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_missing_dma_allocator)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 640, 320, 640, 320);
  struct rlimit original, limited;
  GstFlowReturn flow;
  GstAllocator *saved = gst_allocator_find (NULL);
  TestDmaAllocator *fallback = g_object_new (test_dma_allocator_get_type (), NULL);

  fail_unless (saved != NULL);
  gst_object_ref_sink (fallback);
  expect_tile (fallback, 160, 320);
  fallback->refuse_tile = TRUE;
  configure_request_case (&test, 0);
  set_convert_caps (test.convert, "video/x-raw,format=NV12,width=320,height=320",
      "video/x-raw,format=NV12,width=640,height=320");
  /* Only this test process, only during transform: the lazy allocator
   * cannot open a heap even if one is installed. Existing FDs stay live. */
  fail_unless_equals_int (getrlimit (RLIMIT_NOFILE, &original), 0);
  limited = original;
  limited.rlim_cur = 0;
  gst_allocator_set_default (gst_object_ref (fallback));
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &limited), 0);
  flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, in, out);
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &original), 0);
  gst_allocator_set_default (saved);
  fail_unless_equals_int (fallback->refused_tiles, 0);
  gst_object_unref (fallback);
  fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fake.job_count, 0);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_unavailable_scratch_and_debug_staging)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  g_autoptr (GstBuffer) out = new_nv12_buffer (FALSE, 320, 320, 320, 320);
  guint64 rejected, dropped;

  g_object_set (base, "fit", TRUE, NULL);
  allocator->refuse_size = 320 * 400 * 3 / 2;
  fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320),
      GST_FLOW_NOT_NEGOTIATED);
  allocator->refuse_size = 368 * 368 * 3 / 2;
  fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320),
      GST_FLOW_NOT_NEGOTIATED);
  g_object_get (base, "layout-rejections", &rejected,
      "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (rejected, 2);
  fail_unless_equals_uint64 (dropped, 2);
  g_setenv ("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
  set_convert_caps (test.convert, "video/x-raw,format=NV12,width=320,height=320",
      "video/x-raw,format=NV12,width=320,height=320");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (
          base, in, out), GST_FLOW_NOT_NEGOTIATED);
  g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
  fail_unless_equals_int (fake.process_calls, 0);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_input_stride_and_crop_limits)
{
  const struct {
    GstVideoFormat format;
    gint pitch, rows, x, y, w, h;
    GstFlowReturn expected;
  } cases[] = {
    {GST_VIDEO_FORMAT_YUY2, 328, 320, 0, 0, 320, 320, GST_FLOW_OK},
    {GST_VIDEO_FORMAT_YUY2, 324, 320, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 328, 320, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 320, 321, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 65536, 320, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 320, 65536, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 1, 0, 318, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 0, 0, 319, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 0, 0, 320, 319, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 0, 0, 66, 320, GST_FLOW_NOT_NEGOTIATED}
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 320, 320, 320, 320);

  TestDmaAllocator *alloc = fit_allocator (&test);
  guint64 rejected;
  g_object_set (base, "fit", TRUE, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstVideoFormat format = cases[i].format;
    g_autofree gchar *src = g_strdup_printf ("video/x-raw,format=%s,"
        "width=320,height=320", gst_video_format_to_string (format));
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
    gint stride[GST_VIDEO_MAX_PLANES] = {
      cases[i].pitch * (format == GST_VIDEO_FORMAT_BGRA ? 4 : 2)
    };
    g_autoptr (GstBuffer) in = format == GST_VIDEO_FORMAT_NV16 ?
        new_nv16_buffer (TRUE, 320, 320, cases[i].pitch, cases[i].rows) :
        new_video_buffer (TRUE, format, 320, 320, 1, offsets, stride,
            stride[0] * 320);

    set_convert_caps (test.convert, src, "video/x-raw,format=NV12,width=320,height=320");
    g_object_set (base, "crop-x", cases[i].x, "crop-y", cases[i].y,
        "crop-w", cases[i].w, "crop-h", cases[i].h, NULL);
    fake.job_count = 0;
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (
            base, in, out), cases[i].expected);
    fail_unless_equals_int (fake.job_count, cases[i].expected == GST_FLOW_OK);
  }
  /* Invalid source rectangles must be refused before allocating any
   * surface, not belatedly after constructing the bar list. */
  fail_unless_equals_int (alloc->allocations, 0);
  g_object_get (base, "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (rejected, G_N_ELEMENTS (cases) - 1);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_visible_size_endpoints)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);

  g_object_set (test.convert, "fit", TRUE, NULL);
  expect_tile (allocator, 320, 160);
  fail_unless_equals_int (fit_nv12 (&test, 320, 2, 320, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_bar_source (fake.jobs, allocator);
  check_bar_source (fake.jobs + 1, allocator);
  check_job (fake.jobs, 0, 0, 320, 158);
  check_job (fake.jobs + 1, 0, 160, 320, 160);
  check_job (fake.jobs + 2, 0, 158, 320, 2);
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 8176, 544, 1022, 68), GST_FLOW_OK);
  fail_unless_equals_int (fit_nv12 (&test, 544, 8176, 68, 1022), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 2);
  check_job (fake.jobs, 0, 0, 1022, 68);
  check_job (fake.jobs + 1, 0, 0, 68, 1022);
  /* A legal even crop cannot make an out-of-range backing raster legal. */
  for (guint i = 0; i < 2; i++) {
    g_autoptr (GstBuffer) in = i ?
        new_nv16_buffer (TRUE, 544, 8177, 544, 8192) :
        new_nv16_buffer (TRUE, 8177, 544, 8192, 544);
    g_autoptr (GstBuffer) out = i ?
        new_nv12_buffer (TRUE, 68, 1022, 80, 1024) :
        new_nv12_buffer (TRUE, 1022, 68, 1024, 80);
    set_convert_caps (test.convert, i ?
        "video/x-raw,format=NV16,width=544,height=8177" :
        "video/x-raw,format=NV16,width=8177,height=544", i ?
        "video/x-raw,format=NV12,width=68,height=1022" :
        "video/x-raw,format=NV12,width=1022,height=68");
    g_object_set (test.convert, "crop-w", i ? 544u : 8176u,
        "crop-h", i ? 8176u : 544u, NULL);
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test.convert)->transform (
            GST_BASE_TRANSFORM (test.convert), in, out), GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (fake.job_count, 2);
  }
  g_object_set (test.convert, "crop-w", 0u, "crop-h", 0u, NULL);
  g_object_set (test.convert, "rotation", 270, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 2160, 3840, 640, 360), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_job (fake.jobs + 2, 0, 0, 640, 360);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_checks_scale_minimum_alignment_and_enlargement)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  gint statuses[] = {IM_STATUS_SUCCESS, IM_STATUS_NOT_SUPPORTED, IM_STATUS_FAILED};
  guint i;

  fit_allocator (&test);
  g_object_set (base, "fit", TRUE, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 66, 66, 320, 320),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fit_nv12 (&test, 320, 1600, 320, 320),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fit_nv12 (&test, 4608, 4608, 68, 68),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fit_nv12 (&test, 8180, 8180, 2048, 2048),
      GST_FLOW_NOT_NEGOTIATED);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV16,width=320,height=320",
      "video/x-raw,format=NV12,width=320,height=320");
  {
    g_autoptr (GstBuffer) in = new_nv16_buffer (TRUE, 320, 320, 320, 320);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 320, 320, 320, 320);
    g_object_set (base, "crop-y", 1u, "crop-h", 318u, NULL);
    fail_unless_equals_int (klass->transform (base, in, out),
        GST_FLOW_NOT_NEGOTIATED);
    g_object_set (base, "crop-y", 0u, "crop-h", 0u, NULL);
  }
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=606,height=320",
      "video/x-raw,format=NV12,width=606,height=320");
  {
    g_autoptr (GstBuffer) bad = new_nv12_buffer (TRUE, 606, 320, 606, 320);
    g_autoptr (GstBuffer) good = new_nv12_buffer (TRUE, 606, 320, 608, 320);
    fail_unless_equals_int (klass->transform (base, bad, good),
        GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (klass->transform (base, good, bad),
        GST_FLOW_NOT_NEGOTIATED);
  }
  fail_unless_equals_int (fake.process_calls, 0);
  /* Exactly 68 wide is legal without scratch; neither side may be
   * rounded up over the picture. */
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 456, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_job (fake.jobs, 0, 0, 68, 320);
  check_job (fake.jobs + 1, 388, 0, 68, 320);
  check_job (fake.jobs + 2, 68, 0, 320, 320);
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 606, 320, 606, 320), GST_FLOW_OK);
  check_job (fake.jobs, 0, 0, 606, 320);
  fail_unless_equals_int (fit_nv12 (&test, 4352, 4352, 68, 68), GST_FLOW_OK);
  check_job (fake.jobs + 1, 0, 0, 544, 544);
  check_job (fake.jobs + 2, 0, 0, 68, 68);
  for (i = 0; i < G_N_ELEMENTS (statuses); i++) {
    GstFlowReturn legacy;
    guint before = fake.process_calls;

    fake.process_result = statuses[i];
    g_object_set (base, "fit", FALSE, NULL);
    legacy = fit_nv12 (&test, 320, 180, 3840, 2160);
    g_object_set (base, "fit", TRUE, NULL);
    fail_unless_equals_int (fit_nv12 (&test, 320, 180, 3840, 2160), legacy);
    fail_unless_equals_int (fake.process_calls, before + 2);
    fail_unless_equals_int (fake.last_request.src_rect_width, 320);
    fail_unless_equals_int (fake.last_request.src_rect_height, 180);
    fail_unless_equals_int (fake.last_request.dst_rect_width, 3840);
    fail_unless_equals_int (fake.last_request.dst_rect_height, 2160);
    g_print ("12x backend %d legacy and fit flow %d\n", statuses[i], legacy);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_backend_status_result_and_operation_maps)
{
  const GstMppRgaOperation ops[] = { GST_MPP_RGA_OP_ENCODE_CONVERT,
    GST_MPP_RGA_OP_DECODE_CONVERT, GST_MPP_RGA_OP_JPEG_CONVERT,
    GST_MPP_RGA_OP_CONVERT, GST_MPP_RGA_OP_COMPOSITOR_COPY,
    GST_MPP_RGA_OP_COMPOSITE, GST_MPP_RGA_OP_BAR, GST_MPP_RGA_OP_REDUCE,
    GST_MPP_RGA_OP_ROTATE_CANVAS };
  const struct {
    GstMppRgaResult result;
    GstFlowReturn flow;
  } flows[] = {
    {GST_MPP_RGA_SUCCESS, GST_FLOW_OK},
    {GST_MPP_RGA_UNAVAILABLE, GST_FLOW_NOT_NEGOTIATED},
    {GST_MPP_RGA_TUPLE_DEMOTED, GST_FLOW_NOT_NEGOTIATED},
    {GST_MPP_RGA_BLIT_FAILED, GST_FLOW_ERROR},
    {GST_MPP_RGA_DEVICE_LOST, GST_FLOW_ERROR},
    {GST_MPP_RGA_LAYOUT_REJECTED, GST_FLOW_NOT_NEGOTIATED},
    {GST_MPP_RGA_NOT_SUPPORTED, GST_FLOW_NOT_NEGOTIATED},
    {(GstMppRgaResult) 99, GST_FLOW_ERROR}
  };
  const struct {
    guint32 major, minor, revision;
    gboolean supported;
  } versions[] = {
    {1, 2, 4, TRUE}, {1, 2, 3, FALSE}, {1, 2, 5, TRUE}, {1, 3, 0, TRUE},
    {1, 1, 9, FALSE}, {2, 0, 0, TRUE}, {0, 9, 9, FALSE}, {0, 2, 4, FALSE}
  };
  const struct {
    gint status;
    gboolean ok;
  } statuses[] = {
    {IM_STATUS_SUCCESS, TRUE}, {IM_STATUS_NOERROR, TRUE},
    {IM_STATUS_FAILED, FALSE}, {IM_STATUS_NOT_SUPPORTED, FALSE}, {0, FALSE},
    {3, FALSE}
  };
  const gchar *unknown = gst_mpp_rga_operation_name ((GstMppRgaOperation) 99);

  for (guint i = 0; i < G_N_ELEMENTS (flows); i++)
    fail_unless_equals_int (gst_mpp_rga_result_to_flow (flows[i].result),
        flows[i].flow);
  for (guint i = 0; i < G_N_ELEMENTS (versions); i++) {
    GstMppRgaDriverVersion version = { versions[i].major, versions[i].minor,
      versions[i].revision, "" };

    fail_unless_equals_int (gst_mpp_rga_version_supported (&version),
        versions[i].supported);
  }
  for (guint i = 0; i < G_N_ELEMENTS (statuses); i++)
    fail_unless_equals_int (gst_mpp_rga_status_ok (statuses[i].status),
        statuses[i].ok);
  /* Each operation keeps a diagnostic name of its own; the wording is free. */
  fail_unless (unknown != NULL);
  for (guint i = 0; i < G_N_ELEMENTS (ops); i++) {
    const gchar *name = gst_mpp_rga_operation_name (ops[i]);

    fail_unless (name != NULL);
    fail_if (g_strcmp0 (name, unknown) == 0, "operation %u has no name", i);
    for (guint j = 0; j < i; j++)
      fail_if (g_strcmp0 (name, gst_mpp_rga_operation_name (ops[j])) == 0);
  }
}
GST_END_TEST;

static GstVideoInfo
colorimetry_info (GstVideoFormat format, const gchar * colorimetry)
{
  GstVideoInfo info;

  fail_unless (gst_video_info_set_format (&info, format, 64, 64));
  fail_unless (gst_video_colorimetry_from_string (&info.colorimetry,
          colorimetry));
  return info;
}

GST_START_TEST (test_backend_colorimetry_modes_and_fallback_count)
{
  /* Range:matrix:transfer:primaries; range 1 is full, 2 limited; matrix 1
   * is RGB, 3 BT.709, 4 BT.601, 6 BT.2020. */
  const struct {
    GstVideoFormat in;
    const gchar *in_c;
    GstVideoFormat out;
    const gchar *out_c;
    gboolean expressible;
    gint mode;
  } cases[] = {
    {GST_VIDEO_FORMAT_BGRA, "sRGB", GST_VIDEO_FORMAT_BGRA, "sRGB", TRUE, 0},
    {GST_VIDEO_FORMAT_NV12, "bt709", GST_VIDEO_FORMAT_NV12, "bt709", TRUE, 0},
    {GST_VIDEO_FORMAT_NV12, "bt709", GST_VIDEO_FORMAT_NV12, "bt601", FALSE, 0},
    {GST_VIDEO_FORMAT_BGRA, "sRGB", GST_VIDEO_FORMAT_NV12, "bt601", TRUE,
        IM_RGB_TO_YUV_BT601_LIMIT},
    {GST_VIDEO_FORMAT_BGRA, "sRGB", GST_VIDEO_FORMAT_NV12, "1:4:0:0", TRUE,
        IM_RGB_TO_YUV_BT601_FULL},
    {GST_VIDEO_FORMAT_BGRA, "sRGB", GST_VIDEO_FORMAT_NV12, "bt709", TRUE,
        IM_RGB_TO_YUV_BT709_LIMIT},
    {GST_VIDEO_FORMAT_BGRA, "sRGB", GST_VIDEO_FORMAT_NV12, "1:3:5:1", FALSE, 0},
    {GST_VIDEO_FORMAT_NV12, "bt601", GST_VIDEO_FORMAT_BGRA, "sRGB", TRUE,
        IM_YUV_TO_RGB_BT601_LIMIT},
    {GST_VIDEO_FORMAT_NV12, "1:4:0:0", GST_VIDEO_FORMAT_BGRA, "sRGB", TRUE,
        IM_YUV_TO_RGB_BT601_FULL},
    {GST_VIDEO_FORMAT_NV12, "bt709", GST_VIDEO_FORMAT_BGRA, "sRGB", TRUE,
        IM_YUV_TO_RGB_BT709_LIMIT},
    {GST_VIDEO_FORMAT_NV12, "1:3:5:1", GST_VIDEO_FORMAT_BGRA, "sRGB", FALSE, 0},
    {GST_VIDEO_FORMAT_NV12, "bt2020", GST_VIDEO_FORMAT_BGRA, "sRGB", FALSE, 0},
    {GST_VIDEO_FORMAT_NV12, "0:3:5:1", GST_VIDEO_FORMAT_BGRA, "sRGB", FALSE, 0},
    {GST_VIDEO_FORMAT_BGRA, "2:1:13:1", GST_VIDEO_FORMAT_NV12, "bt709", FALSE, 0},
    {GST_VIDEO_FORMAT_GRAY8, "1:0:0:0", GST_VIDEO_FORMAT_BGRA, "sRGB", FALSE, 0},
  };
  const struct {
    GstVideoFormat format;
    const gchar *colorimetry;
    gint mode;
  } spaces[] = {
    {GST_VIDEO_FORMAT_BGRA, "sRGB", IM_RGB_FULL},
    {GST_VIDEO_FORMAT_BGRA, "2:1:13:1", -1},
    {GST_VIDEO_FORMAT_NV12, "bt601", IM_YUV_BT601_LIMIT_RANGE},
    {GST_VIDEO_FORMAT_NV12, "1:4:0:0", IM_YUV_BT601_FULL_RANGE},
    {GST_VIDEO_FORMAT_NV12, "bt709", IM_YUV_BT709_LIMIT_RANGE},
    {GST_VIDEO_FORMAT_NV12, "1:3:5:1", IM_YUV_BT709_FULL_RANGE},
    {GST_VIDEO_FORMAT_NV12, "bt2020", -1},
    {GST_VIDEO_FORMAT_NV12, "0:3:5:1", -1},
    {GST_VIDEO_FORMAT_GRAY8, "1:0:0:0", -1},
    {GST_VIDEO_FORMAT_GRAY8, "2:0:0:0", -1},
  };
  GstMppConversionStats stats;
  GstMppRgaIm2dRequest request;

  for (guint i = 0; i < G_N_ELEMENTS (spaces); i++) {
    GstVideoInfo info = colorimetry_info (spaces[i].format, spaces[i].colorimetry);

    fail_unless_equals_int (gst_mpp_rga_color_space (&info), spaces[i].mode);
  }
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstVideoInfo in = colorimetry_info (cases[i].in, cases[i].in_c);
    GstVideoInfo out = colorimetry_info (cases[i].out, cases[i].out_c);

    memset (&request, 0x5a, sizeof request);
    fail_unless_equals_int (gst_mpp_rga_request_set_colorimetry (&request, &in,
            &out), cases[i].expressible);
    fail_unless_equals_int (request.src_color_space_mode, IM_COLOR_SPACE_DEFAULT);
    fail_unless_equals_int (request.dst_color_space_mode, cases[i].mode);
    fail_unless (gst_video_colorimetry_is_equal (&request.colorspace_in,
            &in.colorimetry));
    fail_unless (gst_video_colorimetry_is_equal (&request.colorspace_out,
            &out.colorimetry));
    fail_unless_equals_int (request.csc_fallback, !cases[i].expressible);
  }
  gst_mpp_conversion_stats_init (&stats);
  request.csc_fallback = FALSE;
  gst_mpp_rga_count_csc_fallback (&request, &stats);
  fail_unless_equals_uint64 (stats.csc_fallback_frames, 0);
  fail_if (stats.csc_warned);
  for (guint i = 1; i <= 2; i++) {
    request.csc_fallback = TRUE;
    gst_mpp_rga_count_csc_fallback (&request, &stats);
    fail_unless_equals_uint64 (stats.csc_fallback_frames, i);
    fail_unless (stats.csc_warned);
  }
  gst_mpp_conversion_stats_clear (&stats);
}
GST_END_TEST;

GST_START_TEST (test_backend_configure_im2d_order_and_errors)
{
  GstMppRgaIm2dRequest request = { 0, };

  gst_mpp_rga_ensure_api ();
  rga_process_opt = fake_process_opt;
  configured_core = configured_priority = G_MAXUINT64;
  fail_unless_equals_int (gst_mpp_rga_real_configure_im2d (0, 3),
      IM_STATUS_SUCCESS);
  fail_unless_equals_uint64 (configured_core, G_MAXUINT64);
  fail_unless_equals_uint64 (configured_priority, 3);
  fail_unless_equals_int (gst_mpp_rga_real_configure_im2d (2, 5),
      IM_STATUS_SUCCESS);
  fail_unless_equals_uint64 (configured_core, 2);
  fail_unless_equals_uint64 (configured_priority, 5);

  /* A refused core keeps its status and errno and stops before priority. */
  fake_core_status = IM_STATUS_FAILED;
  configured_core = configured_priority = G_MAXUINT64;
  errno = 0;
  fail_unless_equals_int (gst_mpp_rga_real_configure_im2d (2, 5),
      IM_STATUS_FAILED);
  fail_unless_equals_int (errno, ENODEV);
  fail_unless_equals_uint64 (configured_core, 2);
  fail_unless_equals_uint64 (configured_priority, G_MAXUINT64);
  submitted_calls = 0;
  request.core_mask = 2;
  request.priority = 5;
  fail_unless_equals_int (gst_mpp_rga_real_process (&request, NULL),
      IM_STATUS_FAILED);
  fail_unless_equals_int (submitted_calls, 0);
  fake_core_status = IM_STATUS_SUCCESS;

  fake_priority_status = IM_STATUS_INVALID_PARAM;
  errno = 0;
  fail_unless_equals_int (gst_mpp_rga_real_configure_im2d (2, 5),
      IM_STATUS_INVALID_PARAM);
  fail_unless_equals_int (errno, EPERM);
  fail_unless_equals_int (gst_mpp_rga_real_process (&request, NULL),
      IM_STATUS_INVALID_PARAM);
  fail_unless_equals_int (submitted_calls, 0);
  fake_priority_status = IM_STATUS_NOERROR;
  fail_unless_equals_int (gst_mpp_rga_real_configure_im2d (0, 1),
      IM_STATUS_NOERROR);
  fake_priority_status = IM_STATUS_SUCCESS;
}
GST_END_TEST;

GST_START_TEST (test_backend_submit_modes_and_status)
{
  rga_buffer_t src = wrapbuffer_fd_t (11, 64, 48, 80, 48, RK_FORMAT_YCbCr_420_SP);
  rga_buffer_t dst = wrapbuffer_fd_t (12, 32, 24, 32, 32, RK_FORMAT_BGRA_8888);
  rga_buffer_t pat = { 0, };
  im_rect srect = { 2, 4, 60, 40 }, drect = { 0, 2, 32, 22 }, none = { 0, };
  gint fence = 7;

  gst_mpp_rga_ensure_api ();
  rga_process_opt = fake_process_opt;
  submitted_interp = -1;
  fail_unless_equals_int (gst_mpp_rga_submit_full (src, dst, pat, srect, drect,
          none, IM_INTERP_CUBIC, IM_HAL_TRANSFORM_ROT_90, NULL),
      IM_STATUS_SUCCESS);
  fail_unless_equals_int (submitted_usage, IM_HAL_TRANSFORM_ROT_90 | IM_SYNC);
  fail_unless_equals_int (submitted_interp, IM_INTERP_CUBIC);
  fail_unless_equals_int (submitted_src.fd, 11);
  fail_unless_equals_int (submitted_dst.fd, 12);
  fail_unless_equals_int (submitted_srect.x, 2);
  fail_unless_equals_int (submitted_drect.y, 2);
  fake_improcess_status = IM_STATUS_INVALID_PARAM;
  fail_unless_equals_int (gst_mpp_rga_submit_full (src, dst, pat, srect, drect,
          none, IM_INTERP_CUBIC, IM_HAL_TRANSFORM_ROT_90, NULL),
      IM_STATUS_INVALID_PARAM);

  /* Without improcessOpt: the seven-argument call, no interpolation. */
  rga_process_opt = NULL;
  submitted_interp = -1;
  submitted_calls = 0;
  fail_unless_equals_int (gst_mpp_rga_submit_full (src, dst, pat, srect, drect,
          none, IM_INTERP_CUBIC, IM_HAL_TRANSFORM_FLIP_H, NULL),
      IM_STATUS_INVALID_PARAM);
  fail_unless_equals_int (submitted_calls, 1);
  fail_unless_equals_int (submitted_usage, IM_HAL_TRANSFORM_FLIP_H | IM_SYNC);
  fail_unless_equals_int (submitted_interp, -1);
  fail_unless (submitted_srect.x == 2 && submitted_srect.y == 4 &&
      submitted_srect.width == 60 && submitted_srect.height == 40);
  fail_unless (submitted_drect.x == 0 && submitted_drect.y == 2 &&
      submitted_drect.width == 32 && submitted_drect.height == 22);
  fake_improcess_status = IM_STATUS_SUCCESS;

  /* Asynchronous: the fence slot is cleared first, then filled. */
  ledger_begin ();
  rga_process_opt = fake_process_opt_async;
  fail_unless_equals_int (gst_mpp_rga_submit_full (src, dst, pat, srect, drect,
          none, IM_INTERP_LINEAR, IM_HAL_TRANSFORM_ROT_180, &fence),
      IM_STATUS_SUCCESS);
  rga_process_opt = fake_process_opt;
  fail_unless (fence >= 0 && fence != 7);
  fail_unless_equals_int (submitted_usage, IM_HAL_TRANSFORM_ROT_180 | IM_ASYNC);
  fail_unless_equals_int (submitted_interp, IM_INTERP_LINEAR);
  close (fence);
  fail_unless_equals_int (ledger_finish (), 1);
}
GST_END_TEST;

GST_START_TEST (test_backend_resolves_improcess_opt_from_the_runtime)
{
  /* First whatever the installed librga answers, then a library with the
   * symbol and one without. With it, blits take the interpolation and can run
   * asynchronously. Without it they still run, synchronously, through the
   * seven-argument call. */
  rga_buffer_t src = wrapbuffer_fd_t (11, 64, 48, 80, 48, RK_FORMAT_YCbCr_420_SP);
  rga_buffer_t dst = wrapbuffer_fd_t (12, 32, 24, 32, 32, RK_FORMAT_BGRA_8888);
  rga_buffer_t pat = { 0, };
  im_rect rect = { 0, };
  GModule *module = g_module_open ("librga.so.2",
      G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
  gpointer installed = NULL;

  fail_unless (module != NULL);
  if (!g_module_symbol (module, "improcessOpt", &installed))
    installed = NULL;
  for (guint i = 0; i < 3; i++) {
    gpointer expected = i == 0 ? installed : i == 1 ? fake_process_opt : NULL;

    symbol_forced = i > 0;
    forced_symbol = expected;
    /* A stale answer must not survive a library without the symbol. */
    rga_process_opt = fake_process_opt_async;
    fail_unless (gst_mpp_rga_resolve_api (NULL) == rga_module);
    fail_unless (rga_module != NULL);
    fail_unless (rga_process_opt == (GstMppRgaProcessOpt) expected);
    fail_unless_equals_int (gst_mpp_rga_real_async_supported (NULL),
        expected != NULL);
    if (i == 0)
      continue;
    submitted_calls = 0;
    submitted_interp = -1;
    fail_unless_equals_int (gst_mpp_rga_submit_full (src, dst, pat, rect, rect,
            rect, IM_INTERP_CUBIC, IM_HAL_TRANSFORM_ROT_90, NULL),
        IM_STATUS_SUCCESS);
    fail_unless_equals_int (submitted_calls, 1);
    fail_unless_equals_int (submitted_usage, IM_HAL_TRANSFORM_ROT_90 | IM_SYNC);
    fail_unless_equals_int (submitted_interp, expected ? IM_INTERP_CUBIC : -1);
  }
  symbol_forced = FALSE;
  rga_process_opt = fake_process_opt;
  g_module_close (module);
}
GST_END_TEST;

GST_START_TEST (test_backend_real_probe_and_default_backend)
{
  GstMppRgaDriverVersion version;
  GstMppRgaBackend *backend, *again;
  GstMppRgaBackendOps broken;
  gint error = 0;
  guint ioctls;

  /* The default backend is built once from the real operations. */
  backend = gst_mpp_rga_backend_get_default ();
  again = gst_mpp_rga_backend_get_default ();
  fail_unless (backend != NULL && backend == again);
  fail_unless (backend->initialized);
  fail_unless (rga_module != NULL);
  fail_unless (backend->ops.probe == gst_mpp_rga_real_probe);
  fail_unless (backend->ops.init == gst_mpp_rga_real_init);
  fail_unless (backend->ops.blit == gst_mpp_rga_real_blit);
  fail_unless (backend->ops.process == gst_mpp_rga_real_process);
  fail_unless (backend->ops.composite == gst_mpp_rga_real_composite);
  fail_unless (backend->ops.async_supported == gst_mpp_rga_real_async_supported);
  fail_unless (backend->ops.process_async == gst_mpp_rga_real_process_async);
  rga_process_opt = fake_process_opt;
  fail_unless_equals_int (gst_mpp_rga_real_init (NULL), 0);

  ledger_begin ();
  fake_device_fd = -1;
  fake_device_open_errno = EACCES;
  fail_if (gst_mpp_rga_real_probe (NULL, &version, &error));
  fail_unless_equals_int (error, EACCES);

  fake_device_fd = eventfd (0, EFD_CLOEXEC);
  fail_unless (fake_device_fd >= 0);
  ledger_track (fake_device_fd, "device", FALSE);
  fake_device_version = (GstMppRgaDriverVersion) {1, 3, 11, "1.3.11"};
  memset (&version, 0x5a, sizeof version);
  error = -1;
  fail_unless (gst_mpp_rga_real_probe (NULL, &version, &error));
  fail_unless_equals_int (error, 0);
  fail_unless_equals_int (version.major, 1);
  fail_unless_equals_int (version.minor, 3);
  fail_unless_equals_int (version.revision, 11);
  fail_unless_equals_string (version.string, "1.3.11");

  fake_device_ioctl_errno = ENOTTY;
  memset (&version, 0x5a, sizeof version);
  fail_if (gst_mpp_rga_real_probe (NULL, &version, &error));
  fail_unless_equals_int (error, ENOTTY);
  fail_unless_equals_int (version.major, 0);
  fail_unless_equals_int (version.revision, 0);
  fake_device_ioctl_errno = 0;

  /* Initialisation probes once, requires 1.2.4 and terminates the string. */
  fake_device_version = (GstMppRgaDriverVersion) {1, 2, 4, ""};
  memset (fake_device_version.string, 'x', sizeof fake_device_version.string);
  backend = gst_mpp_rga_backend_new (&gst_mpp_rga_real_ops, NULL);
  fail_unless (gst_mpp_rga_backend_init (backend));
  ioctls = fake_device_ioctls;
  fail_unless (backend->available);
  fail_unless_equals_int (strlen (backend->version.string),
      sizeof backend->version.string - 1);
  fail_unless (gst_mpp_rga_backend_init (backend));
  fail_unless_equals_int (fake_device_ioctls, ioctls);
  gst_mpp_rga_backend_free (backend);
  fake_device_version.revision = 3;
  backend = gst_mpp_rga_backend_new (&gst_mpp_rga_real_ops, NULL);
  fail_if (gst_mpp_rga_backend_init (backend));
  fail_if (backend->available);
  gst_mpp_rga_backend_free (backend);
  close (fake_device_fd);
  fake_device_fd = -1;
  fake_device_open_errno = ENOENT;
  backend = gst_mpp_rga_backend_new (&gst_mpp_rga_real_ops, NULL);
  fail_if (gst_mpp_rga_backend_init (backend));
  fail_unless (backend->initialized);
  fail_if (backend->available);
  gst_mpp_rga_backend_free (backend);
  /* The device copy of every successful open was closed exactly once. */
  fail_unless_equals_int (ledger_finish (), 1 + fake_device_opens);
  fail_unless_equals_int (fake_device_opens, 4);

  broken = fake_ops;
  ASSERT_CRITICAL (fail_unless (gst_mpp_rga_backend_new (NULL, NULL) == NULL));
  broken.probe = NULL;
  ASSERT_CRITICAL (fail_unless (gst_mpp_rga_backend_new (&broken, NULL) == NULL));
  broken = fake_ops;
  broken.init = NULL;
  ASSERT_CRITICAL (fail_unless (gst_mpp_rga_backend_new (&broken, NULL) == NULL));
  broken = fake_ops;
  broken.blit = NULL;
  ASSERT_CRITICAL (fail_unless (gst_mpp_rga_backend_new (&broken, NULL) == NULL));
}
GST_END_TEST;

GST_START_TEST (test_backend_process_result_classes)
{
  const struct {
    gint ret, error;
    GstMppRgaResult result;
    guint failures;
  } rows[] = {
    {IM_STATUS_SUCCESS, 0, GST_MPP_RGA_SUCCESS, 0},
    {IM_STATUS_NOERROR, 0, GST_MPP_RGA_SUCCESS, 0},
    {IM_STATUS_FAILED, 0, GST_MPP_RGA_BLIT_FAILED, 1},
    {IM_STATUS_OUT_OF_MEMORY, 0, GST_MPP_RGA_BLIT_FAILED, 1},
    {IM_STATUS_NOT_SUPPORTED, 0, GST_MPP_RGA_NOT_SUPPORTED, 1},
    {IM_STATUS_INVALID_PARAM, 0, GST_MPP_RGA_NOT_SUPPORTED, 1},
    {IM_STATUS_ILLEGAL_PARAM, 0, GST_MPP_RGA_NOT_SUPPORTED, 1},
    {IM_STATUS_ERROR_VERSION, 0, GST_MPP_RGA_NOT_SUPPORTED, 1},
    {-ENODEV, 0, GST_MPP_RGA_DEVICE_LOST, 0},
    {IM_STATUS_FAILED, ENODEV, GST_MPP_RGA_DEVICE_LOST, 0},
  };
  GstMppRgaIm2dRequest request = { 0, };

  for (guint async = 0; async <= 1; async++) {
    for (guint i = 0; i < G_N_ELEMENTS (rows); i++) {
      FakeRga fake = {.available = TRUE, .async_supported = TRUE,
        .process_result = rows[i].ret, .async_result = rows[i].ret,
        .process_errno = rows[i].error};
      GstMppRgaBackend *backend = gst_mpp_rga_backend_new (&fake_ops, &fake);
      gint fence = -1;
      GstMppRgaResult result = async ?
          gst_mpp_rga_backend_process_async (backend, GST_MPP_RGA_OP_BAR,
          GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_BGRA, &request, &fence) :
          gst_mpp_rga_backend_process (backend, GST_MPP_RGA_OP_BAR,
          GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_BGRA, &request);

      fail_unless_equals_int (result, rows[i].result);
      fail_unless_equals_int (fake.process_calls + fake.process_async_calls, 1);
      fail_unless_equals_int (fake.keys[0].operation, GST_MPP_RGA_OP_BAR);
      fail_unless_equals_int (fake.keys[0].in_format, GST_VIDEO_FORMAT_NV12);
      fail_unless_equals_int (fake.keys[0].out_format, GST_VIDEO_FORMAT_BGRA);
      fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (backend,
              GST_MPP_RGA_OP_BAR, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_BGRA),
          rows[i].failures);
      fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (backend,
              GST_MPP_RGA_OP_BAR, GST_VIDEO_FORMAT_BGRA, GST_VIDEO_FORMAT_NV12),
          0);
      if (async) {
        fail_unless (fence >= 0);
        close (fence);
      }
      if (rows[i].result == GST_MPP_RGA_DEVICE_LOST) {
        /* A lost device refuses every later request without submitting. */
        fail_if (backend->available);
        fail_unless_equals_int (gst_mpp_rga_backend_process (backend,
                GST_MPP_RGA_OP_BAR, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_BGRA,
                &request), GST_MPP_RGA_UNAVAILABLE);
        fail_unless_equals_int (fake.process_calls + fake.process_async_calls, 1);
      }
      gst_mpp_rga_backend_free (backend);
    }
  }
  {
    FakeRga fake = {.available = FALSE, .process_result = IM_STATUS_SUCCESS};
    GstMppRgaBackendOps no_process = fake_ops;
    GstMppRgaBackend *backend = gst_mpp_rga_backend_new (&fake_ops, &fake);

    fail_unless_equals_int (gst_mpp_rga_backend_process (backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
            &request), GST_MPP_RGA_UNAVAILABLE);
    fail_unless_equals_int (fake.process_calls, 0);
    gst_mpp_rga_backend_free (backend);
    fake.available = TRUE;
    no_process.process = NULL;
    backend = gst_mpp_rga_backend_new (&no_process, &fake);
    fail_unless_equals_int (gst_mpp_rga_backend_process (backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
            &request), GST_MPP_RGA_UNAVAILABLE);
    gst_mpp_rga_backend_free (backend);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_im2d_wraps_output_fd_and_pitch)
{
  /* Width and pitch differ on both sides and every surface has its own
   * descriptor. What reaches improcess must write the output buffer, never
   * the source, and keep the 1088-pixel pitch apart from the 1080-pixel
   * width, in FD mode and in cached-handle mode. */
  const ExpectedJob jobs[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,1080,656}, {0,0,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,1080,656}, {0,1264,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {0,0,1920,1080}, {0,656,1080,608},
        0, FALSE}
  };

  for (guint cache = 0; cache <= 1; cache++) {
    FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
    TestConvert test;
    TestDmaAllocator *alloc;
    GstBuffer *in, *out;
    struct stat output, actual;

    ledger_begin ();
    if (cache)
      g_setenv ("GST_MPP_RGA_HANDLE_CACHE", "1", TRUE);
    test = test_convert_new (&fake);
    g_unsetenv ("GST_MPP_RGA_HANDLE_CACHE");
    alloc = fit_allocator (&test);
    in = new_nv12_buffer (TRUE, 1920, 1080, 1936, 1088);
    out = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
    {
      ExpectedImage images[] = {
        [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 1920, 1080, 1936, 1088},
        [TILE] = {-1, GST_VIDEO_FORMAT_NV12, 1088, 656, 1088, 656},
        [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, 1080, 1920, 1088, 1920}
      };

      expect_tile (alloc, 1080, 656);
      configure_request_case (&test, 0);
      set_convert_caps (test.convert,
          "video/x-raw,format=NV12,width=1920,height=1080,colorimetry=bt709",
          "video/x-raw,format=NV12,width=1080,height=1920,colorimetry=bt709");
      seam_calls = 0;
      cache_transform (&test, in, out);
      images[TILE].fd = alloc->tile_fd;
      if (!cache)
        check_request_list (&fake, images, jobs, G_N_ELEMENTS (jobs));
    }
    fail_unless_equals_int (seam_calls, 3);
    fail_unless_equals_int (fstat (buffer_fd (out), &output), 0);
    for (guint k = 0; k < 3; k++) {
      const rga_buffer_t *src = &seam_src[k], *dst = &seam_dst[k];
      gboolean handles = cache && k == 2;

      fail_unless_equals_int (dst->handle != 0, handles);
      fail_unless_equals_int (src->handle != 0, handles);
      fail_unless_equals_int (fstat (handles ? imported_fds[dst->handle] :
              dst->fd, &actual), 0);
      fail_unless (actual.st_dev == output.st_dev &&
          actual.st_ino == output.st_ino, "job %u does not write the output", k);
      fail_unless_equals_int (fstat (handles ? imported_fds[src->handle] :
              src->fd, &actual), 0);
      fail_if (actual.st_dev == output.st_dev && actual.st_ino == output.st_ino,
          "job %u reads the output", k);
      fail_unless_equals_int (dst->width, 1080);
      fail_unless_equals_int (dst->wstride, 1088);
      fail_unless_equals_int (dst->height, 1920);
      fail_unless_equals_int (dst->hstride, 1920);
      fail_unless_equals_int (src->width, k < 2 ? 1088 : 1920);
      fail_unless_equals_int (src->wstride, k < 2 ? 1088 : 1936);
      fail_unless_equals_int (src->height, k < 2 ? 656 : 1080);
      fail_unless_equals_int (src->hstride, k < 2 ? 656 : 1088);
    }
    gst_buffer_unref (in);
    gst_buffer_unref (out);
    test_convert_clear (&test);
    /* Input, output and tile; with the cache also the converter's copy of
     * each frame descriptor and the import's copy of that. */
    fail_unless_equals_int (ledger_finish (), cache ? 7 : 3);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_failed_bar_keeps_borrowed_tile)
{
  /* A bar only borrows the cached black tile. When the bar fails, the tile
   * stays open and readable, the next frame reuses the same descriptor
   * generation, and teardown closes it exactly once. */
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .fail_job = 1};
  TestConvert test;
  TestDmaAllocator *alloc;
  GstBaseTransform *base;
  GstBuffer *in, *out;
  LedgerEntry tile;
  guint8 y = 0;

  ledger_begin ();
  test = test_convert_new (&fake);
  base = GST_BASE_TRANSFORM (test.convert);
  alloc = fit_allocator (&test);
  expect_tile (alloc, 1080, 656);
  in = new_nv12_buffer (TRUE, 1920, 1080, 1936, 1088);
  out = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
  g_object_set (base, "fit", TRUE, NULL);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=1920,height=1080,colorimetry=bt709",
      "video/x-raw,format=NV12,width=1080,height=1920,colorimetry=bt709");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          in, out), GST_FLOW_ERROR);
  fail_unless_equals_int (fake.job_count, 1);
  fail_unless_equals_int (alloc->tiles, 1);
  fail_unless_equals_int (fake.jobs[0].src_fd, alloc->tile_fd);
  tile = ledger_entry (alloc->tile_fd);
  fail_unless_equals_int (tile.state, LEDGER_OPEN);
  fail_unless_equals_int (tile.closes, 0);
  fail_unless_equals_int (pread (alloc->tile_fd, &y, 1, 0), 1);
  fail_unless_equals_int (y, 16);

  fake.fail_job = 0;
  fake.job_count = 0;
  y = 0;
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          in, out), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  fail_unless_equals_int (alloc->tiles, 1);
  fail_unless_equals_int (fake.jobs[0].src_fd, alloc->tile_fd);
  fail_unless_equals_int (fake.jobs[1].src_fd, alloc->tile_fd);
  fail_unless_equals_int (ledger_entry (alloc->tile_fd).generation,
      tile.generation);
  fail_unless_equals_int (ledger_entry (alloc->tile_fd).state, LEDGER_OPEN);
  fail_unless_equals_int (pread (alloc->tile_fd, &y, 1, 0), 1);
  fail_unless_equals_int (y, 16);
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
  fail_unless_equals_int (ledger_finish (), 3);
}
GST_END_TEST;

static void
ledger_fit_case (guint depth, gboolean reduce, guint fail_job, guint flush_job)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .fail_job = fail_job, .flush_job = flush_job};
  guint jobs = reduce ? 5 : 3;
  GstFlowReturn expected = fail_job ? GST_FLOW_ERROR :
      flush_job ? GST_FLOW_FLUSHING : GST_FLOW_OK;
  TestConvert test;
  TestDmaAllocator *alloc;
  GstBaseTransform *base;
  GstBuffer *in, *out;
  guint opened;

  /* At depth one the last job is the asynchronous one. */
  if (depth && fail_job == jobs) {
    fake.fail_job = 0;
    fake.async_result = IM_STATUS_FAILED;
  }
  ledger_begin ();
  test = test_convert_new (&fake);
  base = GST_BASE_TRANSFORM (test.convert);
  alloc = fit_allocator (&test);
  fake.flush_target = base;
  configure_request_case (&test, depth);
  in = reduce ? new_nv12_buffer (TRUE, 2880, 2880, 2880, 2880) :
      new_nv12_buffer (TRUE, 1920, 1080, 1936, 1088);
  out = reduce ? new_nv12_buffer (TRUE, 386, 320, 400, 320) :
      new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
  set_convert_caps (test.convert, reduce ?
      "video/x-raw,format=NV12,width=2880,height=2880,colorimetry=bt709" :
      "video/x-raw,format=NV12,width=1920,height=1080,colorimetry=bt709",
      reduce ? "video/x-raw,format=NV12,width=386,height=320,colorimetry=bt709" :
      "video/x-raw,format=NV12,width=1080,height=1920,colorimetry=bt709");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          in, out), expected);
  fail_unless_equals_int (fake.job_count,
      fail_job ? fail_job : flush_job ? flush_job : jobs);
  opened = 2 + alloc->allocations + fake.fences_handed_out;
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
  fail_unless_equals_int (ledger_finish (), opened);
  g_print ("LEDGER depth=%u reduce=%d fail=%u flush=%u descriptors=%u\n",
      depth, reduce, fail_job, flush_job, opened);
}

GST_START_TEST (test_fit_descriptor_ledger_on_success_error_and_flush)
{
  /* Every job of a direct and of a reduced, rotated-canvas plan, in both
   * submission modes: success, a failure at each job and a complete flush
   * at each job. Frames, tile, scratch surfaces and fences are each closed
   * exactly once, and none while its buffer still owns it. */
  for (guint depth = 0; depth <= 1; depth++) {
    for (guint reduce = 0; reduce <= 1; reduce++) {
      guint jobs = reduce ? 5 : 3;

      ledger_fit_case (depth, reduce, 0, 0);
      for (guint job = 1; job <= jobs; job++) {
        ledger_fit_case (depth, reduce, job, 0);
        ledger_fit_case (depth, reduce, 0, job);
      }
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_async_im2d_submission_matches_the_request)
{
  /* The asynchronous picture goes through the real submission path. It
   * wraps the same buffers as a synchronous job, asks for IM_ASYNC instead
   * of IM_SYNC, and its release fence is closed once by the frame record. */
  const ExpectedJob jobs[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,1080,656}, {0,0,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,1080,656}, {0,1264,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {0,0,1920,1080}, {0,656,1080,608},
        0, TRUE}
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE, .async_im2d = TRUE,
    .async_supported = TRUE};
  TestConvert test;
  TestDmaAllocator *alloc;
  GstBaseTransform *base;
  GstBuffer *in, *out;

  ledger_begin ();
  test = test_convert_new (&fake);
  base = GST_BASE_TRANSFORM (test.convert);
  alloc = fit_allocator (&test);
  expect_tile (alloc, 1080, 656);
  in = new_nv12_buffer (TRUE, 1920, 1080, 1936, 1088);
  out = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
  {
    ExpectedImage images[] = {
      [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 1920, 1080, 1936, 1088},
      [TILE] = {-1, GST_VIDEO_FORMAT_NV12, 1088, 656, 1088, 656},
      [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, 1080, 1920, 1088, 1920}
    };

    configure_request_case (&test, 1);
    set_convert_caps (test.convert,
        "video/x-raw,format=NV12,width=1920,height=1080,colorimetry=bt709",
        "video/x-raw,format=NV12,width=1080,height=1920,colorimetry=bt709");
    seam_calls = 0;
    cache_transform (&test, in, out);
    images[TILE].fd = alloc->tile_fd;
    check_request_list (&fake, images, jobs, G_N_ELEMENTS (jobs));
  }
  fail_unless_equals_int (fake.fences_handed_out, 1);
  fail_unless_equals_int (seam_calls, 3);
  fail_unless_equals_int (submitted_usage, IM_ASYNC);
  fail_unless_equals_int (seam_dst[2].fd, buffer_fd (out));
  fail_unless_equals_int (seam_dst[2].width, 1080);
  fail_unless_equals_int (seam_dst[2].wstride, 1088);
  fail_unless_equals_int (seam_src[2].fd, buffer_fd (in));
  fail_unless_equals_int (seam_src[2].wstride, 1936);
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
  fail_unless_equals_int (ledger_finish (), 4);
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_closes_every_descriptor)
{
  /* A refused output, its recovery and end-of-stream still close every
   * frame, pool buffer and fence exactly once, with and without fit. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test;
    TestDmaAllocator *alloc;
    GstHarness *h;
    GstBuffer *held[2] = { NULL, NULL };
    const guint order[] = { 0, 1, 3 };
    guint opened;

    ledger_begin ();
    test = test_convert_new (&fake);
    alloc = fit_allocator (&test);
    h = refusal_harness (&test, alloc, fit_modes[m]);
    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
    fail_unless_equals_int (push_second (h, 1, NULL), GST_FLOW_OK);
    fail_unless_equals_int (refuse_output (h, alloc, held), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_ERROR);
    recover_output (alloc, held, 0);
    fail_unless_equals_int (push_second (h, 3, NULL), GST_FLOW_OK);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    opened = 4 + alloc->allocations + fake.fences_handed_out;
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_equals_int (ledger_finish (), opened);
  }
}
GST_END_TEST;

/* The RGA surface format each caps format must reach the hardware as. */
static gint
expected_rga_format (GstVideoFormat format)
{
  switch (format) {
    case GST_VIDEO_FORMAT_NV12:
      return RK_FORMAT_YCbCr_420_SP;
    case GST_VIDEO_FORMAT_NV16:
      return RK_FORMAT_YCbCr_422_SP;
    case GST_VIDEO_FORMAT_NV21:
      return RK_FORMAT_YCrCb_420_SP;
    case GST_VIDEO_FORMAT_NV61:
      return RK_FORMAT_YCrCb_422_SP;
    case GST_VIDEO_FORMAT_I420:
      return RK_FORMAT_YCbCr_420_P;
    case GST_VIDEO_FORMAT_YUY2:
      return RK_FORMAT_YUYV_422;
    case GST_VIDEO_FORMAT_UYVY:
      return RK_FORMAT_UYVY_422;
    case GST_VIDEO_FORMAT_BGR:
      return RK_FORMAT_BGR_888;
    case GST_VIDEO_FORMAT_RGB:
      return RK_FORMAT_RGB_888;
    case GST_VIDEO_FORMAT_BGRA:
      return RK_FORMAT_BGRA_8888;
    case GST_VIDEO_FORMAT_RGBA:
      return RK_FORMAT_RGBA_8888;
    case GST_VIDEO_FORMAT_RGB16:
      return RK_FORMAT_BGR_565;
    default:
      fail ("no RGA format for %s", gst_video_format_to_string (format));
      return 0;
  }
}

/* A DMA-BUF frame with the default GstVideoInfo layout and a matching meta. */
static GstBuffer *
standard_buffer (GstVideoFormat format, gint width, gint height)
{
  GstVideoInfo info;

  fail_unless (gst_video_info_set_format (&info, format, width, height));
  return new_video_buffer (TRUE, format, width, height,
      GST_VIDEO_INFO_N_PLANES (&info), info.offset, info.stride,
      GST_VIDEO_INFO_SIZE (&info));
}

typedef struct
{
  GstVideoFormat format;
  GstVideoFormat meta_format;
  gint meta_width, meta_height;
  guint n_planes;
  gsize offsets[3];
  gint strides[3];
  gsize size;
  gboolean no_meta;
  gint wstride, hstride;
} LayoutCase;

/* Run one 64x48 layout through a plain conversion against a BGRA peer, on
 * the input or the output side. A zero wstride means it must be refused. */
static void
check_layout (const LayoutCase * c, gboolean output_side)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autofree gchar *caps = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=%s,width=64,height=48", gst_video_format_to_string (c->format));
  const gchar *peer_caps =
      "video/x-raw(memory:DMABuf),format=BGRA,width=64,height=48";
  GstBuffer *peer = standard_buffer (GST_VIDEO_FORMAT_BGRA, 64, 48);
  GstBuffer *image = new_video_buffer (TRUE,
      c->meta_format ? c->meta_format : c->format,
      c->meta_width ? c->meta_width : 64, c->meta_height ? c->meta_height : 48,
      c->n_planes, c->offsets, c->strides, c->size);
  const GstMppRgaIm2dRequest *r = &fake.last_request;
  guint64 rejected = 0;
  GstFlowReturn flow;

  if (c->no_meta)
    fail_unless (gst_buffer_remove_meta (image,
            (GstMeta *) gst_buffer_get_video_meta (image)));
  set_convert_caps (test.convert, output_side ? peer_caps : caps,
      output_side ? caps : peer_caps);
  flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
      output_side ? peer : image, output_side ? image : peer);
  g_object_get (test.convert, "layout-rejections", &rejected, NULL);
  if (!c->wstride) {
    fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_uint64 (rejected, 1);
    fail_unless_equals_int (fake.process_calls, 0);
  } else if (output_side) {
    fail_unless_equals_int (flow, GST_FLOW_OK);
    fail_unless_equals_uint64 (rejected, 0);
    fail_unless_equals_int (fake.process_calls, 1);
    fail_unless_equals_int (r->dst_fd, buffer_fd (image));
    fail_unless_equals_int (r->dst_format, expected_rga_format (c->format));
    fail_unless_equals_int (r->dst_width, 64);
    fail_unless_equals_int (r->dst_height, 48);
    fail_unless_equals_int (r->dst_wstride, c->wstride);
    fail_unless_equals_int (r->dst_hstride, c->hstride);
    fail_unless_equals_int (r->src_format, RK_FORMAT_BGRA_8888);
  } else {
    fail_unless_equals_int (flow, GST_FLOW_OK);
    fail_unless_equals_uint64 (rejected, 0);
    fail_unless_equals_int (fake.process_calls, 1);
    fail_unless_equals_int (r->src_fd, buffer_fd (image));
    fail_unless_equals_int (r->src_format, expected_rga_format (c->format));
    fail_unless_equals_int (r->src_width, 64);
    fail_unless_equals_int (r->src_height, 48);
    fail_unless_equals_int (r->src_wstride, c->wstride);
    fail_unless_equals_int (r->src_hstride, c->hstride);
    fail_unless_equals_int (r->dst_format, RK_FORMAT_BGRA_8888);
  }
  gst_buffer_unref (image);
  gst_buffer_unref (peer);
  test_convert_clear (&test);
}

GST_START_TEST (test_layout_matrix_accepts_linear_images_and_rejects_each_rule)
{
  /* 64x48 with an 80-pixel pitch where the format allows one. Each refusal
   * breaks exactly one rule of an otherwise accepted layout. */
  const LayoutCase cases[] = {
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 4000}, {80, 80}, 6000, FALSE, 80, 50},
    {GST_VIDEO_FORMAT_NV21, 0, 0, 0, 2, {0, 4000}, {80, 80}, 6000, FALSE, 80, 50},
    {GST_VIDEO_FORMAT_NV16, 0, 0, 0, 2, {0, 3920}, {80, 80}, 7840, FALSE, 80, 49},
    {GST_VIDEO_FORMAT_NV61, 0, 0, 0, 2, {0, 3920}, {80, 80}, 7840, FALSE, 80, 49},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4000, 5000}, {80, 40, 40}, 6000,
        FALSE, 80, 50},
    {GST_VIDEO_FORMAT_YUY2, 0, 0, 0, 1, {0}, {160}, 7680, FALSE, 80, 48},
    {GST_VIDEO_FORMAT_UYVY, 0, 0, 0, 1, {0}, {160}, 7680, FALSE, 80, 48},
    {GST_VIDEO_FORMAT_RGB16, 0, 0, 0, 1, {0}, {160}, 7680, FALSE, 80, 48},
    {GST_VIDEO_FORMAT_BGR, 0, 0, 0, 1, {0}, {240}, 11520, FALSE, 80, 48},
    {GST_VIDEO_FORMAT_RGB, 0, 0, 0, 1, {0}, {240}, 11520, FALSE, 80, 48},
    {GST_VIDEO_FORMAT_BGRA, 0, 0, 0, 1, {0}, {320}, 15360, FALSE, 80, 48},
    {GST_VIDEO_FORMAT_RGBA, 0, 0, 0, 1, {0}, {320}, 15360, FALSE, 80, 48},
    /* Without a meta the negotiated default layout applies. */
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 3072}, {64, 64}, 4608, TRUE, 64, 48},
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV21, 0, 0, 2, {0, 4000}, {80, 80},
        6000, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 66, 0, 2, {0, 4000}, {80, 80}, 6000, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 50, 2, {0, 4000}, {80, 80}, 6000, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 1, {0}, {80}, 6000, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {16, 4016}, {80, 80}, 6016, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 4000}, {0, 0}, 6000, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_YUY2, 0, 0, 0, 1, {0}, {161}, 7728, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGR, 0, 0, 0, 1, {0}, {242}, 11616, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGRA, 0, 0, 0, 1, {0}, {322}, 15456, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 4000}, {80, 96}, 8000, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 0}, {80, 80}, 6000, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 4001}, {80, 80}, 6001, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 3760}, {80, 80}, 5640, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 3920}, {80, 80}, 5920, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 4000}, {80, 80}, 5999, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV16, 0, 0, 0, 2, {0, 3920}, {80, 80}, 7839, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV16, 0, 0, 0, 2, {0, 3760}, {80, 80}, 7520, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4050, 5050}, {81, 40, 40}, 6050,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4000, 5200}, {80, 48, 48}, 6400,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4000, 5000}, {80, 40, 48}, 6200,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 0, 1000}, {80, 40, 40}, 6000,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4001, 5001}, {80, 40, 40}, 6001,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 3760, 4680}, {80, 40, 40}, 5600,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 3920, 4880}, {80, 40, 40}, 5840,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4000, 5040}, {80, 40, 40}, 6040,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4000, 5000}, {80, 40, 40}, 5999,
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGRA, 0, 0, 0, 1, {0}, {252}, 12096, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGRA, 0, 0, 0, 1, {0}, {320}, 15359, FALSE, 0, 0},
    /* A chroma offset that is a multiple of the chroma pitch only. */
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 4040, 5040}, {80, 40, 40}, 6040,
        FALSE, 0, 0},
    /* An even vertical stride that is still shorter than the frame. */
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 2, {0, 3680}, {80, 80}, 5520, FALSE, 0, 0},
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 3680, 4600}, {80, 40, 40}, 5520,
        FALSE, 0, 0},
    /* The negotiated default layout of every plane count and pixel size. */
    {GST_VIDEO_FORMAT_I420, 0, 0, 0, 3, {0, 3072, 3840}, {64, 32, 32}, 4608,
        TRUE, 64, 48},
    {GST_VIDEO_FORMAT_NV16, 0, 0, 0, 2, {0, 3072}, {64, 64}, 6144, TRUE, 64, 48},
    {GST_VIDEO_FORMAT_YUY2, 0, 0, 0, 1, {0}, {128}, 6144, TRUE, 64, 48},
    {GST_VIDEO_FORMAT_BGR, 0, 0, 0, 1, {0}, {192}, 9216, TRUE, 64, 48},
    {GST_VIDEO_FORMAT_BGRA, 0, 0, 0, 1, {0}, {256}, 12288, TRUE, 64, 48},
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    check_layout (&cases[i], FALSE);
    check_layout (&cases[i], TRUE);
  }
}
GST_END_TEST;

GST_START_TEST (test_output_meta_added_from_negotiated_layout)
{
  /* An output without a meta gets one describing the layout RGA wrote. */
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBuffer *input = standard_buffer (GST_VIDEO_FORMAT_BGRA, 64, 48);
  GstBuffer *output = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GstVideoMeta *meta;

  fail_unless (gst_buffer_remove_meta (output,
          (GstMeta *) gst_buffer_get_video_meta (output)));
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=BGRA,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          input, output), GST_FLOW_OK);
  fail_if (gst_buffer_get_video_meta (input) == NULL);
  meta = gst_buffer_get_video_meta (output);
  fail_unless (meta != NULL);
  fail_unless_equals_int (meta->flags, GST_VIDEO_FRAME_FLAG_NONE);
  fail_unless_equals_int (meta->format, GST_VIDEO_FORMAT_NV12);
  fail_unless_equals_int (meta->width, 64);
  fail_unless_equals_int (meta->height, 48);
  fail_unless_equals_int (meta->n_planes, 2);
  fail_unless_equals_uint64 (meta->offset[0], 0);
  fail_unless_equals_uint64 (meta->offset[1], 64 * 48);
  fail_unless_equals_int (meta->stride[0], 64);
  fail_unless_equals_int (meta->stride[1], 64);
  fail_unless_equals_int (fake.last_request.dst_hstride, 48);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

static void
check_geometry (GstVideoFormat in_format, GstVideoFormat out_format,
    gint out_width, gint out_height, guint x, guint y, guint w, guint h,
    gboolean accepted)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autofree gchar *in_caps = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=%s,width=64,height=48", gst_video_format_to_string (in_format));
  g_autofree gchar *out_caps = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=%s,width=%d,height=%d", gst_video_format_to_string (out_format),
      out_width, out_height);
  GstBuffer *input = standard_buffer (in_format, 64, 48);
  GstBuffer *output = standard_buffer (out_format, out_width, out_height);
  const GstMppRgaIm2dRequest *r = &fake.last_request;
  guint64 rejected = 0;

  g_object_set (test.convert, "crop-x", x, "crop-y", y, "crop-w", w,
      "crop-h", h, NULL);
  set_convert_caps (test.convert, in_caps, out_caps);
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          input, output), accepted ? GST_FLOW_OK : GST_FLOW_NOT_NEGOTIATED);
  g_object_get (test.convert, "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (rejected, !accepted);
  fail_unless_equals_int (fake.process_calls, accepted);
  if (accepted) {
    fail_unless_equals_int (r->src_x, x);
    fail_unless_equals_int (r->src_y, y);
    fail_unless_equals_int (r->src_rect_width, w ? w : 64 - x);
    fail_unless_equals_int (r->src_rect_height, h ? h : 48 - y);
    fail_unless_equals_int (r->dst_rect_width, out_width);
    fail_unless_equals_int (r->dst_rect_height, out_height);
  }
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}

GST_START_TEST (test_crop_and_output_geometry_rules)
{
  /* A zero crop width or height means the rest of the frame. 4:2:0 needs
   * even crop coordinates and sizes, 4:2:2 even horizontal ones, RGB none. */
  const struct {
    GstVideoFormat format;
    guint x, y, w, h;
    gboolean accepted;
  } crops[] = {
    {GST_VIDEO_FORMAT_NV12, 64, 0, 0, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 62, 0, 0, 0, TRUE},
    {GST_VIDEO_FORMAT_NV12, 0, 48, 0, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 46, 0, 0, TRUE},
    {GST_VIDEO_FORMAT_NV12, 2, 0, 64, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 2, 0, 62, 0, TRUE},
    {GST_VIDEO_FORMAT_NV12, 0, 2, 0, 48, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 2, 0, 46, TRUE},
    {GST_VIDEO_FORMAT_NV12, 1, 0, 0, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 1, 0, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 3, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 0, 5, FALSE},
    {GST_VIDEO_FORMAT_NV21, 0, 0, 0, 5, FALSE},
    {GST_VIDEO_FORMAT_I420, 0, 1, 0, 0, FALSE},
    {GST_VIDEO_FORMAT_I420, 2, 2, 4, 6, TRUE},
    {GST_VIDEO_FORMAT_NV16, 1, 0, 2, 0, FALSE},
    {GST_VIDEO_FORMAT_NV16, 0, 1, 0, 0, TRUE},
    {GST_VIDEO_FORMAT_NV16, 0, 0, 3, 0, FALSE},
    {GST_VIDEO_FORMAT_NV16, 0, 0, 0, 5, TRUE},
    {GST_VIDEO_FORMAT_NV61, 1, 0, 0, 0, FALSE},
    {GST_VIDEO_FORMAT_NV61, 0, 3, 4, 5, TRUE},
    {GST_VIDEO_FORMAT_YUY2, 0, 0, 5, 0, FALSE},
    {GST_VIDEO_FORMAT_YUY2, 0, 1, 0, 3, TRUE},
    {GST_VIDEO_FORMAT_UYVY, 3, 0, 0, 0, FALSE},
    {GST_VIDEO_FORMAT_UYVY, 2, 3, 2, 3, TRUE},
    {GST_VIDEO_FORMAT_BGRA, 1, 1, 3, 5, TRUE},
    {GST_VIDEO_FORMAT_BGRA, 63, 0, 0, 0, TRUE},
    {GST_VIDEO_FORMAT_BGRA, 0, 47, 1, 0, TRUE},
    {GST_VIDEO_FORMAT_BGR, 1, 0, 0, 1, TRUE},
    /* An origin outside the frame is refused even with an explicit size. */
    {GST_VIDEO_FORMAT_NV12, 100, 0, 16, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 100, 0, 16, FALSE},
    /* Each 4:2:0 value is checked on its own, with the others even. */
    {GST_VIDEO_FORMAT_NV12, 1, 0, 62, 0, FALSE},
    {GST_VIDEO_FORMAT_NV12, 1, 1, 62, 46, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 1, 61, 46, FALSE},
    {GST_VIDEO_FORMAT_NV12, 0, 0, 61, 47, FALSE},
  };
  const struct {
    GstVideoFormat format;
    gint width, height;
    gboolean accepted;
  } outputs[] = {
    {GST_VIDEO_FORMAT_NV12, 62, 48, TRUE},
    {GST_VIDEO_FORMAT_NV12, 63, 48, FALSE},
    {GST_VIDEO_FORMAT_NV12, 62, 47, FALSE},
    {GST_VIDEO_FORMAT_NV12, 63, 47, FALSE},
    {GST_VIDEO_FORMAT_NV21, 63, 48, FALSE},
    {GST_VIDEO_FORMAT_I420, 62, 47, FALSE},
    {GST_VIDEO_FORMAT_I420, 62, 46, TRUE},
    {GST_VIDEO_FORMAT_NV16, 63, 48, FALSE},
    {GST_VIDEO_FORMAT_NV16, 62, 47, TRUE},
    {GST_VIDEO_FORMAT_NV61, 63, 48, FALSE},
    {GST_VIDEO_FORMAT_YUY2, 63, 48, FALSE},
    {GST_VIDEO_FORMAT_YUY2, 62, 47, TRUE},
    {GST_VIDEO_FORMAT_UYVY, 63, 48, FALSE},
    {GST_VIDEO_FORMAT_BGR, 63, 47, TRUE},
    {GST_VIDEO_FORMAT_BGRA, 63, 47, TRUE},
  };

  for (guint i = 0; i < G_N_ELEMENTS (crops); i++)
    check_geometry (crops[i].format, GST_VIDEO_FORMAT_BGRA, 64, 48, crops[i].x,
        crops[i].y, crops[i].w, crops[i].h, crops[i].accepted);
  for (guint i = 0; i < G_N_ELEMENTS (outputs); i++)
    check_geometry (GST_VIDEO_FORMAT_BGRA, outputs[i].format, outputs[i].width,
        outputs[i].height, 0, 0, 0, 0, outputs[i].accepted);
}
GST_END_TEST;

static guint
latency_messages (GstBus * bus)
{
  guint count = 0;
  GstMessage *message;

  while ((message = gst_bus_pop_filtered (bus, GST_MESSAGE_LATENCY))) {
    count++;
    gst_message_unref (message);
  }
  return count;
}

GST_START_TEST (test_properties_round_trip_and_side_effects)
{
  FakeRga fake = {.available = TRUE, .async_supported = TRUE,
    .async_result = IM_STATUS_SUCCESS, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstElement *element = GST_ELEMENT (test.convert);
  GstBaseTransform *base = GST_BASE_TRANSFORM (element);
  GstMppConversionStats *stats = gst_mpp_conversion_stats_get (G_OBJECT (element));
  g_autoptr (GstBus) bus = gst_bus_new ();
  guint depth = 9, x = 9, y = 9, w = 9, h = 9, core = 9;
  gint interp = 9, rotation = 9, priority = 9;
  gboolean hflip = TRUE, vflip = TRUE, fit = TRUE;
  guint64 fallback, dropped, rejected, csc;

  /* A fresh element converts into a separate output and honours QoS. */
  fail_if (gst_base_transform_is_in_place (base));
  fail_if (gst_base_transform_is_passthrough (base));
  fail_unless (gst_base_transform_is_qos_enabled (base));
  g_object_get (element, "async-depth", &depth, "crop-x", &x, "crop-y", &y,
      "crop-w", &w, "crop-h", &h, "core-mask", &core, "interpolation", &interp,
      "rotation", &rotation, "priority", &priority, "hflip", &hflip,
      "vflip", &vflip, "fit", &fit, NULL);
  fail_unless (depth == 0 && x == 0 && y == 0 && w == 0 && h == 0 && core == 0);
  fail_unless (interp == IM_INTERP_DEFAULT && rotation == 0 && priority == 0);
  fail_if (hflip || vflip || fit);

  gst_element_set_bus (element, bus);
  gst_pad_check_reconfigure (base->srcpad);
  g_object_set (element, "async-depth", 1, NULL);
  fail_unless_equals_int (latency_messages (bus), 1);
  g_object_set (element, "async-depth", 1, NULL);
  fail_unless_equals_int (latency_messages (bus), 0);
  /* Only geometry changes renegotiate the source pad. */
  g_object_set (element, "interpolation", IM_INTERP_CUBIC, "hflip", TRUE,
      "vflip", FALSE, "core-mask", GST_RGA_CORE_RGA3_CORE1, "priority", 4, NULL);
  fail_if (gst_pad_check_reconfigure (base->srcpad));
  g_object_set (element, "rotation", 90, NULL);
  fail_unless (gst_pad_check_reconfigure (base->srcpad));
  g_object_set (element, "crop-x", 2u, NULL);
  fail_unless (gst_pad_check_reconfigure (base->srcpad));
  g_object_set (element, "crop-y", 4u, NULL);
  fail_unless (gst_pad_check_reconfigure (base->srcpad));
  g_object_set (element, "crop-w", 6u, NULL);
  fail_unless (gst_pad_check_reconfigure (base->srcpad));
  g_object_set (element, "crop-h", 8u, NULL);
  fail_unless (gst_pad_check_reconfigure (base->srcpad));
  g_object_set (element, "fit", TRUE, NULL);
  fail_unless (gst_pad_check_reconfigure (base->srcpad));
  g_object_set (element, "fit", TRUE, NULL);
  fail_if (gst_pad_check_reconfigure (base->srcpad));
  g_object_get (element, "async-depth", &depth, "crop-x", &x, "crop-y", &y,
      "crop-w", &w, "crop-h", &h, "core-mask", &core, "interpolation", &interp,
      "rotation", &rotation, "priority", &priority, "hflip", &hflip,
      "vflip", &vflip, "fit", &fit, NULL);
  fail_unless_equals_int (depth, 1);
  fail_unless_equals_int (x, 2);
  fail_unless_equals_int (y, 4);
  fail_unless_equals_int (w, 6);
  fail_unless_equals_int (h, 8);
  fail_unless_equals_int (core, GST_RGA_CORE_RGA3_CORE1);
  fail_unless_equals_int (interp, IM_INTERP_CUBIC);
  fail_unless_equals_int (rotation, 90);
  fail_unless_equals_int (priority, 4);
  fail_unless (hflip && !vflip && fit);
  g_object_set (element, "hflip", FALSE, "vflip", TRUE, NULL);
  g_object_get (element, "hflip", &hflip, "vflip", &vflip, NULL);
  fail_unless (!hflip && vflip);
  g_object_set (element, "async-depth", 0, NULL);
  fail_unless_equals_int (latency_messages (bus), 1);

  /* Fit is fixed once the element is past READY. */
  fail_unless_equals_int (gst_element_set_state (element, GST_STATE_READY),
      GST_STATE_CHANGE_SUCCESS);
  g_object_set (element, "fit", FALSE, NULL);
  g_object_get (element, "fit", &fit, NULL);
  fail_if (fit);
  fail_unless_equals_int (gst_element_set_state (element, GST_STATE_PAUSED),
      GST_STATE_CHANGE_SUCCESS);
  g_object_set (element, "fit", TRUE, NULL);
  g_object_get (element, "fit", &fit, NULL);
  fail_if (fit);
  fail_unless_equals_int (gst_element_set_state (element, GST_STATE_NULL),
      GST_STATE_CHANGE_SUCCESS);
  g_object_set (element, "fit", TRUE, NULL);
  g_object_get (element, "fit", &fit, NULL);
  fail_unless (fit);

  /* Each counter reports its own statistic. */
  gst_mpp_conversion_stats_layout_rejected (stats);
  for (guint i = 0; i < 2; i++)
    gst_mpp_conversion_stats_dropped (stats);
  for (guint i = 0; i < 3; i++)
    gst_mpp_conversion_stats_fallback (stats);
  g_mutex_lock (&stats->lock);
  stats->csc_fallback_frames = 4;
  g_mutex_unlock (&stats->lock);
  g_object_get (element, "conversion-fallback-frames", &fallback,
      "conversion-dropped-frames", &dropped, "layout-rejections", &rejected,
      "csc-fallback-frames", &csc, NULL);
  fail_unless_equals_uint64 (fallback, 3);
  fail_unless_equals_uint64 (dropped, 2);
  fail_unless_equals_uint64 (rejected, 1);
  fail_unless_equals_uint64 (csc, 4);
  gst_element_set_bus (element, NULL);
  test_convert_clear (&test);

  {
    /* Without an asynchronous runtime the depth stays synchronous. */
    FakeRga sync_only = {.available = TRUE, .async_supported = FALSE};
    TestConvert other = test_convert_new (&sync_only);

    g_object_set (other.convert, "async-depth", 1, NULL);
    g_object_get (other.convert, "async-depth", &depth, NULL);
    fail_unless_equals_int (depth, 0);
    test_convert_clear (&other);
  }
}
GST_END_TEST;

static void
hold_next_fence_query (void)
{
  g_mutex_lock (&sync_hold_lock);
  sync_hold = TRUE;
  g_mutex_unlock (&sync_hold_lock);
}

static gboolean
fence_query_held (void)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  gboolean held;

  g_mutex_lock (&sync_hold_lock);
  while (!sync_held &&
      g_cond_wait_until (&sync_hold_cond, &sync_hold_lock, deadline));
  held = sync_held;
  g_mutex_unlock (&sync_hold_lock);
  return held;
}

static void
release_fence_query (void)
{
  g_mutex_lock (&sync_hold_lock);
  sync_held = FALSE;
  g_cond_broadcast (&sync_hold_cond);
  g_mutex_unlock (&sync_hold_lock);
}

typedef struct
{
  GstRgaConvert *convert;
  GstBuffer *frame;
  gint fence;
  GstFlowReturn flow;
  GstBuffer *out;
} PipelinedCall;

static gpointer
release_in_thread (gpointer data)
{
  PipelinedCall *call = data;

  call->flow = gst_rga_convert_release_pipelined (call->convert, call->frame,
      call->fence, &call->out);
  return NULL;
}

static GstClockTime upstream_min, upstream_max;
static gboolean upstream_answers;

static gboolean
answer_latency (GstPad * pad, GstObject * parent, GstQuery * query)
{
  (void) pad;
  (void) parent;
  if (GST_QUERY_TYPE (query) != GST_QUERY_LATENCY)
    return FALSE;
  gst_query_set_latency (query, TRUE, upstream_min, upstream_max);
  return upstream_answers;
}

static gboolean
query_latency (GstRgaConvert * convert, GstClockTime * min, GstClockTime * max)
{
  GstQuery *query = gst_query_new_latency ();
  gboolean live = FALSE;
  gboolean ok = gst_pad_query (GST_BASE_TRANSFORM_SRC_PAD (convert), query);

  if (ok)
    gst_query_parse_latency (query, &live, min, max);
  gst_query_unref (query);
  fail_unless (!ok || live);
  return ok;
}

GST_START_TEST (test_latency_query_adds_one_frame_at_depth_one)
{
  FakeRga fake = {.available = TRUE, .async_supported = TRUE,
    .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstPad *upstream = gst_pad_new ("upstream", GST_PAD_SRC);
  GstPad *sink = GST_BASE_TRANSFORM_SINK_PAD (test.convert);
  GstClockTime min = 0, max = 0;
  const gchar *nv12 = "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48";
  g_autofree gchar *at30 = g_strconcat (nv12, ",framerate=30/1", NULL);
  g_autofree gchar *at60 = g_strconcat (nv12, ",framerate=60/1", NULL);
  g_autofree gchar *still = g_strconcat (nv12, ",framerate=0/1", NULL);

  gst_pad_set_query_function (upstream, answer_latency);
  fail_unless_equals_int (gst_pad_link (upstream, sink), GST_PAD_LINK_OK);
  gst_pad_set_active (upstream, TRUE);
  upstream_answers = TRUE;
  upstream_min = 10 * GST_MSECOND;
  upstream_max = 100 * GST_MSECOND;

  /* Without caps there is no frame duration to add. */
  g_object_set (test.convert, "async-depth", 1, NULL);
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND);
  fail_unless_equals_uint64 (max, 100 * GST_MSECOND);
  set_convert_caps (test.convert, at30, at30);
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND + 33333333);
  fail_unless_equals_uint64 (max, 100 * GST_MSECOND + 33333333);
  upstream_max = GST_CLOCK_TIME_NONE;
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND + 33333333);
  fail_unless_equals_uint64 (max, GST_CLOCK_TIME_NONE);
  upstream_max = 100 * GST_MSECOND;
  set_convert_caps (test.convert, at60, at60);
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND + 16666666);
  fail_unless_equals_uint64 (max, 100 * GST_MSECOND + 16666666);
  set_convert_caps (test.convert, still, still);
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND);
  set_convert_caps (test.convert, at30, at30);
  g_object_set (test.convert, "async-depth", 0, NULL);
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND);
  fail_unless_equals_uint64 (max, 100 * GST_MSECOND);
  upstream_answers = FALSE;
  g_object_set (test.convert, "async-depth", 1, NULL);
  fail_if (query_latency (test.convert, &min, &max));
  gst_pad_set_active (upstream, FALSE);
  gst_pad_unlink (upstream, sink);
  gst_object_unref (upstream);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fence_wait_lasts_the_timeout_then_disables_async)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstBus) bus = gst_bus_new ();
  GstBuffer *input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *out = NULL;
  GstMessage *message;
  GError *error = NULL;
  guint64 dropped = 0;
  gint64 started;
  gint fds[2];

  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  fail_unless_equals_int (pipe (fds), 0);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_new (), fds[0], &out), GST_FLOW_OK);
  fail_unless (out == NULL);
  /* The time limit is the behaviour here: an unsignalled frame is given up
   * only after the whole 100 ms wait. */
  started = g_get_monotonic_time ();
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_new (), eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), &out),
      GST_FLOW_OK);
  fail_unless (g_get_monotonic_time () - started >= 100 * 1000);
  fail_unless (out == NULL);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  /* Async stays off until the next start. */
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  fail_unless_equals_int (fake.process_async_calls, 0);
  fail_unless_equals_int (write (fds[1], "x", 1), 1);
  fail_unless (klass->stop (base));
  fail_unless (klass->start (base));
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless (klass->stop (base));

  /* An error fence drops its frame, reports it and turns async off too. */
  fail_unless (klass->start (base));
  g_atomic_int_set (&fake_sync_status, -1);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_new (), eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), &out),
      GST_FLOW_OK);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_new (), eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), &out),
      GST_FLOW_ERROR);
  fail_unless (out == NULL);
  message = pop_error (bus);
  gst_message_parse_error (message, &error, NULL);
  fail_unless (g_error_matches (error, GST_RESOURCE_ERROR,
          GST_RESOURCE_ERROR_FAILED));
  g_clear_error (&error);
  gst_message_unref (message);
  g_atomic_int_set (&fake_sync_status, 1);
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 2);
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless (klass->stop (base));
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  close (fds[1]);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_flush_inside_a_fence_wait_returns_flushing)
{
  /* The wait is caught inside its fence query. A flush that starts there
   * ends the wait; a whole flush that completes there must not let the
   * flushed frame out even when its fence then completes. */
  for (guint pair = 0; pair <= 1; pair++) {
    FakeRga fake = {.available = TRUE, .async_supported = TRUE,
      .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
    GstBuffer *waiting = gst_buffer_new (), *out = NULL;
    PipelinedCall call = { test.convert, gst_buffer_new (),
      eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), GST_FLOW_OK, NULL };
    GThread *thread;

    g_object_set (test.convert, "async-depth", 1, NULL);
    fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
            gst_buffer_ref (waiting), eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK),
            &out), GST_FLOW_OK);
    g_atomic_int_set (&fake_sync_status, 0);
    hold_next_fence_query ();
    thread = g_thread_new ("fence-wait", release_in_thread, &call);
    fail_unless (fence_query_held ());
    klass->sink_event (base, gst_event_new_flush_start ());
    if (pair) {
      klass->sink_event (base, gst_event_new_flush_stop (FALSE));
      g_atomic_int_set (&fake_sync_status, 1);
    }
    release_fence_query ();
    g_thread_join (thread);
    fail_unless_equals_int (call.flow, GST_FLOW_FLUSHING);
    fail_unless (call.out == NULL);
    if (!pair)
      klass->sink_event (base, gst_event_new_flush_stop (FALSE));
    g_atomic_int_set (&fake_sync_status, 1);
    fail_unless (klass->stop (base));
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    gst_buffer_unref (waiting);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_start_refused_while_a_fence_wait_is_active)
{
  FakeRga fake = {.available = TRUE, .async_supported = TRUE,
    .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstBus) bus = gst_bus_new ();
  GstBuffer *waiting = gst_buffer_new (), *out = NULL;
  PipelinedCall call = { test.convert, gst_buffer_new (),
    eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), GST_FLOW_ERROR, NULL };
  GstMessage *message;
  GError *error = NULL;
  GThread *thread;

  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (test.convert, "async-depth", 1, NULL);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (waiting), eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), &out),
      GST_FLOW_OK);
  hold_next_fence_query ();
  thread = g_thread_new ("fence-wait", release_in_thread, &call);
  fail_unless (fence_query_held ());
  fail_if (klass->start (base));
  message = pop_error (bus);
  gst_message_parse_error (message, &error, NULL);
  fail_unless (g_error_matches (error, GST_RESOURCE_ERROR,
          GST_RESOURCE_ERROR_BUSY));
  g_clear_error (&error);
  gst_message_unref (message);
  release_fence_query ();
  g_thread_join (thread);
  fail_unless_equals_int (call.flow, GST_FLOW_OK);
  fail_unless (call.out == waiting);
  gst_buffer_unref (call.out);
  fail_unless (klass->stop (base));
  fail_unless (klass->start (base));
  fail_unless (klass->stop (base));
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  gst_buffer_unref (waiting);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_flushing_refuses_submission_and_output)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  GstHarness *h = refusal_harness (&test, alloc, FALSE);
  GstBaseTransform *base = GST_BASE_TRANSFORM (h->element);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv12_buffer (TRUE, 320, 320, 320, 320), *out = NULL;

  fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
  klass->sink_event (base, gst_event_new_flush_start ());
  fail_unless_equals_int (klass->submit_input_buffer (base, FALSE,
          gst_buffer_ref (input)), GST_FLOW_FLUSHING);
  fail_unless (base->queued_buf == NULL);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 1);
  fail_unless_equals_int (klass->generate_output (base, &out), GST_FLOW_FLUSHING);
  fail_unless (out == NULL);
  fail_unless_equals_int (fake.process_async_calls, 1);
  klass->sink_event (base, gst_event_new_flush_stop (FALSE));
  fail_unless_equals_int (push_second (h, 1, NULL), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_async_calls, 2);
  gst_buffer_unref (input);
  gst_harness_teardown (h);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_quarantine_reaped_by_submit_generate_and_release)
{
  /* Each entry point reaps finished quarantined frames before its work. */
  for (guint entry = 0; entry < 3; entry++) {
    FakeRga fake = {.available = TRUE, .async_supported = TRUE,
      .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
    GstBuffer *held = gst_buffer_new (), *out = NULL;
    gint fds[2];

    g_object_set (test.convert, "async-depth", 1, NULL);
    fail_unless_equals_int (pipe (fds), 0);
    fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
            gst_buffer_ref (held), fds[0], &out), GST_FLOW_OK);
    klass->sink_event (base, gst_event_new_flush_start ());
    klass->sink_event (base, gst_event_new_flush_stop (FALSE));
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (held), 2);
    fail_unless_equals_int (write (fds[1], "x", 1), 1);
    if (entry == 0) {
      klass->submit_input_buffer (base, FALSE, gst_buffer_new ());
    } else if (entry == 1) {
      klass->generate_output (base, &out);
      fail_unless (out == NULL);
    } else {
      fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
              gst_buffer_new (), eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), &out),
          GST_FLOW_OK);
      fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (held), 2);
      fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
              gst_buffer_new (), eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK), &out),
          GST_FLOW_OK);
      gst_clear_buffer (&out);
    }
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (held), 1);
    fail_unless (klass->stop (base));
    close (fds[1]);
    gst_buffer_unref (held);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_qos_drop_and_depth_zero_in_async_mode)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  GstHarness *h = refusal_harness (&test, alloc, FALSE);
  const guint order[] = { 0 };

  /* A frame QoS drops never reaches RGA and is not an error. */
  fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
  fail_unless (gst_harness_push_upstream_event (h,
          gst_event_new_qos (GST_QOS_TYPE_UNDERFLOW, 0.5, 10 * GST_SECOND, 0)));
  fail_unless_equals_int (push_second (h, 1, NULL), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  pull_seconds (h, order, G_N_ELEMENTS (order));
  gst_harness_teardown (h);
  test_convert_clear (&test);

  {
    /* Depth zero stays synchronous even when the runtime could go async. */
    FakeRga sync = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert other = test_convert_new (&sync);
    TestDmaAllocator *pool = fit_allocator (&other);
    GstHarness *zero = refusal_harness (&other, pool, FALSE);

    g_object_set (other.convert, "async-depth", 0, NULL);
    fail_unless_equals_int (push_second (zero, 0, NULL), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (zero), 1);
    fail_unless_equals_int (sync.process_calls, 1);
    fail_unless_equals_int (sync.process_async_calls, 0);
    pull_seconds (zero, order, G_N_ELEMENTS (order));
    gst_harness_teardown (zero);
    test_convert_clear (&other);
  }
}
GST_END_TEST;

GST_START_TEST (test_async_depth_with_debug_staging_keeps_frame_order)
{
  /* Staged frames complete synchronously inside the asynchronous path and
   * keep its one-frame delay and order. */
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstHarness *h;
  const gchar *caps = "video/x-raw,format=NV12,width=320,height=320,"
      "framerate=30/1";
  const guint order[] = { 0, 1, 2 };

  fit_allocator (&test);
  g_setenv ("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
  gst_object_ref_sink (test.convert);
  g_object_set (test.convert, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_caps_str (h, caps, caps);
  for (guint i = 0; i < 3; i++) {
    GstBuffer *in = new_nv12_buffer (FALSE, 320, 320, 320, 320);

    GST_BUFFER_PTS (in) = i * GST_SECOND;
    fail_unless_equals_int (gst_harness_push (h, in), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), i ? 1 : 0);
    if (i) {
      GstBuffer *out = gst_harness_pull (h);

      fail_unless_equals_uint64 (GST_BUFFER_PTS (out), (i - 1) * GST_SECOND);
      gst_buffer_unref (out);
    }
  }
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  pull_seconds (h, order + 2, 1);
  fail_unless_equals_int (fake.process_calls, 3);
  fail_unless_equals_int (fake.process_async_calls, 0);
  gst_harness_teardown (h);
  g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_debug_staging_copies_input_and_output)
{
  /* With CPU copies allowed, system-memory frames go through DMA-BUF staging
   * in both directions, each staging buffer is released, and the copy is
   * counted. A refused staging allocation refuses the frame. */
  for (guint refuse = 0; refuse <= 2; refuse++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .copy_pixels = TRUE};
    TestConvert test;
    TestDmaAllocator *alloc;
    GstBaseTransform *base;
    GstBuffer *input = new_nv12_buffer (FALSE, 64, 48, 64, 48);
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
    gint strides[GST_VIDEO_MAX_PLANES] = { 256 };
    GstBuffer *output = new_video_buffer (FALSE, GST_VIDEO_FORMAT_BGRA, 64, 48,
        1, offsets, strides, 256 * 48);
    guint8 head = 0x21, tail = 0x42, edge[2] = { 0, 0 };
    guint64 fallback = 9;

    ledger_begin ();
    test = test_convert_new (&fake);
    base = GST_BASE_TRANSFORM (test.convert);
    alloc = fit_allocator (&test);
    alloc->refuse_size = refuse == 1 ? 64 * 48 * 3 / 2 : refuse == 2 ? 256 * 48 : 0;
    fail_unless_equals_int (gst_buffer_fill (input, 0, &head, 1), 1);
    fail_unless_equals_int (gst_buffer_fill (input, 64 * 48 * 3 / 2 - 1, &tail,
            1), 1);
    g_setenv ("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
    set_convert_caps (test.convert, "video/x-raw,format=NV12,width=64,height=48",
        "video/x-raw,format=BGRA,width=64,height=48");
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
            input, output), refuse ? GST_FLOW_NOT_NEGOTIATED : GST_FLOW_OK);
    g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
    g_object_get (test.convert, "conversion-fallback-frames", &fallback, NULL);
    fail_unless_equals_uint64 (fallback, !refuse);
    fail_unless_equals_int (fake.process_calls, !refuse);
    if (!refuse) {
      const GstMppRgaIm2dRequest *r = &fake.last_request;

      fail_unless (r->src_fd >= 0 && r->dst_fd >= 0 && r->src_fd != r->dst_fd);
      fail_unless_equals_int (r->src_wstride, 64);
      fail_unless_equals_int (r->src_hstride, 48);
      fail_unless_equals_int (r->dst_wstride, 64);
      fail_unless_equals_int (alloc->allocations, 2);
      fail_unless_equals_int (gst_buffer_extract (output, 0, edge, 1), 1);
      fail_unless_equals_int (gst_buffer_extract (output, 256 * 48 - 1, edge + 1,
              1), 1);
      fail_unless_equals_int (edge[0], head ^ 0xff);
      fail_unless_equals_int (edge[1], tail ^ 0xff);
    }
    gst_buffer_unref (input);
    gst_buffer_unref (output);
    test_convert_clear (&test);
    /* Every staging buffer was released, including after a refusal. */
    fail_unless_equals_int (ledger_finish (), refuse == 2 ? 1 : refuse ? 0 : 2);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_fence_descriptor_zero_is_closed)
{
  /* Zero is a valid release fence and is closed with its frame. Preserve the
   * runner's stdin around the case. */
  gint saved = fcntl (STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .fence_at_zero = TRUE};
  TestConvert test;
  GstBaseTransform *base;
  GstBuffer *in, *out;

  fail_unless (saved >= 0 || errno == EBADF);
  ledger_begin ();
  test = test_convert_new (&fake);
  base = GST_BASE_TRANSFORM (test.convert);
  fit_allocator (&test);
  configure_request_case (&test, 1);
  in = new_nv12_buffer (TRUE, 1920, 1080, 1936, 1088);
  out = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=1920,height=1080,colorimetry=bt709",
      "video/x-raw,format=NV12,width=1080,height=1920,colorimetry=bt709");
  cache_transform (&test, in, out);
  fail_unless_equals_int (fake.fences_handed_out, 1);
  fail_unless_equals_int (fake.fences[0], 0);
  fail_unless_equals_int (ledger_entry (0).state, LEDGER_OPEN);
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
  fail_unless_equals_int (ledger_finish (), 4);
  if (saved >= 0) {
    fail_unless_equals_int (dup2 (saved, STDIN_FILENO), STDIN_FILENO);
    close (saved);
  }
}
GST_END_TEST;

GST_START_TEST (test_cache_import_failure_parameters_and_release)
{
  /* Imports describe the buffer's pitch and rows, own a close-on-exec copy
   * of its descriptor, and a refused import falls back to descriptors for
   * both sides without leaking its copy. Disposal releases every import. */
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test;
  GstBuffer *in, *out;
  const GstMppRgaIm2dRequest *r = &fake.last_request;
  guint imports_before;

  ledger_begin ();
  g_setenv ("GST_MPP_RGA_HANDLE_CACHE", "1", TRUE);
  test = test_convert_new (&fake);
  g_unsetenv ("GST_MPP_RGA_HANDLE_CACHE");
  in = new_nv12_buffer (TRUE, 64, 48, 80, 50);
  out = standard_buffer (GST_VIDEO_FORMAT_BGRA, 64, 48);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=BGRA,width=64,height=48");
  g_mutex_lock (&import_lock);
  failed_imports = 1;
  imports_before = import_calls;
  g_mutex_unlock (&import_lock);
  cache_transform (&test, in, out);
  fail_unless_equals_int (r->src_handle, 0);
  fail_unless_equals_int (r->dst_handle, 0);
  fail_unless_equals_int (r->src_fd, buffer_fd (in));
  fail_unless_equals_int (r->dst_fd, buffer_fd (out));
  cache_transform (&test, in, out);
  fail_unless (r->src_handle != 0 && r->dst_handle != 0);
  fail_unless_equals_int (imported_params[r->src_handle].width, 80);
  fail_unless_equals_int (imported_params[r->src_handle].height, 50);
  fail_unless_equals_int (imported_params[r->src_handle].format,
      RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (imported_params[r->dst_handle].width, 64);
  fail_unless_equals_int (imported_params[r->dst_handle].height, 48);
  fail_unless_equals_int (imported_params[r->dst_handle].format,
      RK_FORMAT_BGRA_8888);
  fail_unless (imported_cloexec[r->src_handle]);
  fail_unless (imported_cloexec[r->dst_handle]);
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
  g_mutex_lock (&import_lock);
  fail_unless_equals_int (release_calls, import_calls);
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (import_calls - imports_before, 2);
  g_mutex_unlock (&import_lock);
  /* Frames, three converter copies (one closed after the refused import)
   * and the two successful imports' copies. */
  fail_unless_equals_int (ledger_finish (), 2 + 3 + 2);
}
GST_END_TEST;

GST_START_TEST (test_metas_follow_the_frame_except_layout_and_crop)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  const gchar *caps = "video/x-raw(memory:DMABuf),format=NV12,width=64,"
      "height=48,framerate=30/1";
  g_autoptr (GstCaps) clock = gst_caps_new_empty_simple ("timestamp/x-test");
  GstBuffer *in = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48), *out;
  GstVideoCropMeta *crop = gst_buffer_add_video_crop_meta (in);
  GstReferenceTimestampMeta *reference;
  GstHarness *h;
  gpointer state = NULL;
  GstMeta *meta;
  guint layouts = 0;

  crop->x = 2;
  crop->y = 2;
  crop->width = 60;
  crop->height = 44;
  gst_buffer_add_reference_timestamp_meta (in, clock, 1234, GST_CLOCK_TIME_NONE);
  gst_object_ref_sink (test.convert);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
  gst_harness_set_caps_str (h, caps, caps);
  fail_unless_equals_int (gst_harness_push (h, in), GST_FLOW_OK);
  out = gst_harness_pull (h);
  fail_unless (gst_buffer_get_video_crop_meta (out) == NULL);
  reference = gst_buffer_get_reference_timestamp_meta (out, clock);
  fail_unless (reference != NULL);
  fail_unless_equals_uint64 (reference->timestamp, 1234);
  while ((meta = gst_buffer_iterate_meta (out, &state)))
    layouts += meta->info->api == GST_VIDEO_META_API_TYPE;
  fail_unless_equals_int (layouts, 1);
  gst_buffer_unref (out);
  gst_harness_teardown (h);
  test_convert_clear (&test);
}
GST_END_TEST;

static GstBufferPool *
configured_pool (GstAllocator * allocator, GstCaps * caps, guint size,
    guint min, guint max)
{
  GstBufferPool *pool = gst_video_buffer_pool_new ();
  GstStructure *config = gst_buffer_pool_get_config (pool);

  gst_buffer_pool_config_set_params (config, caps, size, min, max);
  if (allocator)
    gst_buffer_pool_config_set_allocator (config, allocator, NULL);
  fail_unless (gst_buffer_pool_set_config (pool, config));
  return pool;
}

static void
check_nth_pool (GstQuery * query, guint index, GstBufferPool * expected,
    guint size, guint min, guint max)
{
  GstBufferPool *pool = NULL;
  guint s, mn, mx;

  gst_query_parse_nth_allocation_pool (query, index, &pool, &s, &mn, &mx);
  if (expected)
    fail_unless (pool == expected, "pool %u is not the expected one", index);
  if (size)
    fail_unless_equals_int (s, size);
  fail_unless_equals_int (mn, min);
  fail_unless_equals_int (mx, max);
  gst_clear_object (&pool);
}

static GstAllocator *
nth_param_allocator (GstQuery * query, guint index)
{
  GstAllocator *allocator = NULL;

  gst_query_parse_nth_allocation_param (query, index, &allocator, NULL);
  if (allocator)
    gst_object_unref (allocator);
  return allocator;
}

/* Run an allocation vmethod with no descriptor available, so no dma-heap
 * device can be opened on any host. */
static gboolean
without_descriptors (gboolean (*vmethod) (GstBaseTransform *, GstQuery *,
        GstQuery *), gboolean (*decide) (GstBaseTransform *, GstQuery *),
    GstBaseTransform * base, GstQuery * query)
{
  struct rlimit original, limited;
  gboolean result;

  fail_unless_equals_int (getrlimit (RLIMIT_NOFILE, &original), 0);
  limited = original;
  limited.rlim_cur = 0;
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &limited), 0);
  result = vmethod ? vmethod (base, NULL, query) : decide (base, query);
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &original), 0);
  return result;
}

GST_START_TEST (test_decide_allocation_prefers_dmabuf_pools_and_params)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstCaps) dma = caps_from_string (
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48");
  g_autoptr (GstCaps) sys = caps_from_string (
      "video/x-raw,format=NV12,width=64,height=48");
  g_autoptr (GstCaps) gray = caps_from_string (
      "video/x-raw(memory:DMABuf),format=GRAY8,width=64,height=48");
  GstAllocator *heap = g_object_new (test_dma_allocator_get_type (), NULL);
  GstAllocator *other = gst_dmabuf_allocator_new ();
  GstQuery *query;
  GstBufferPool *plain, *first, *second, *pool = NULL;
  GstStructure *config;
  GstAllocator *pool_allocator = NULL;
  guint size, min, max;

  gst_object_ref_sink (heap);
  /* The first DMA-BUF offer moves to the front with its own size and limits;
   * the pool it replaces keeps its own. Its allocator becomes the param. */
  query = gst_query_new_allocation (dma, TRUE);
  plain = configured_pool (NULL, sys, 5000, 3, 7);
  first = configured_pool (heap, dma, 6000, 4, 9);
  second = configured_pool (heap, dma, 7000, 5, 11);
  gst_query_add_allocation_pool (query, plain, 5000, 3, 7);
  gst_query_add_allocation_pool (query, first, 6000, 4, 9);
  gst_query_add_allocation_pool (query, second, 7000, 5, 11);
  fail_unless (klass->decide_allocation (base, query));
  check_nth_pool (query, 0, first, 6000, 4, 9);
  check_nth_pool (query, 1, plain, 5000, 3, 7);
  check_nth_pool (query, 2, second, 7000, 5, 11);
  fail_unless_equals_int (gst_query_get_n_allocation_params (query), 1);
  fail_unless (nth_param_allocator (query, 0) == heap);
  gst_query_unref (query);

  /* Already first: nothing moves. An offered param is kept. */
  query = gst_query_new_allocation (dma, TRUE);
  gst_query_add_allocation_pool (query, first, 6000, 4, 9);
  gst_query_add_allocation_pool (query, plain, 5000, 3, 7);
  gst_query_add_allocation_param (query, other, NULL);
  fail_unless (klass->decide_allocation (base, query));
  check_nth_pool (query, 0, first, 6000, 4, 9);
  check_nth_pool (query, 1, plain, 5000, 3, 7);
  fail_unless_equals_int (gst_query_get_n_allocation_params (query), 1);
  fail_unless (nth_param_allocator (query, 0) == other);
  gst_query_unref (query);

  /* No DMA-BUF offer for DMA-BUF caps: our own pool replaces the first, or
   * is added when there is none, on the element's allocator. */
  for (guint offers = 0; offers <= 1; offers++) {
    query = gst_query_new_allocation (dma, TRUE);
    if (offers)
      gst_query_add_allocation_pool (query, plain, 5000, 3, 7);
    fail_unless (klass->decide_allocation (base, query));
    fail_unless_equals_int (gst_query_get_n_allocation_pools (query), 1);
    gst_query_parse_nth_allocation_pool (query, 0, &pool, &size, &min, &max);
    fail_unless (pool != NULL && pool != plain);
    fail_unless_equals_int (size, 64 * 48 * 3 / 2);
    fail_unless_equals_int (min, 2);
    fail_unless_equals_int (max, 0);
    config = gst_buffer_pool_get_config (pool);
    gst_buffer_pool_config_get_allocator (config, &pool_allocator, NULL);
    fail_unless (pool_allocator == GST_ALLOCATOR (alloc));
    gst_structure_free (config);
    gst_clear_object (&pool);
    fail_unless_equals_int (gst_query_get_n_allocation_params (query), 1);
    fail_unless (nth_param_allocator (query, 0) == GST_ALLOCATOR (alloc));
    gst_query_unref (query);
  }

  /* System memory gets neither our pool nor our allocator: the only param is
   * the parent's default, which names none. */
  query = gst_query_new_allocation (sys, TRUE);
  fail_unless (klass->decide_allocation (base, query));
  fail_unless_equals_int (gst_query_get_n_allocation_pools (query), 0);
  fail_unless_equals_int (gst_query_get_n_allocation_params (query), 1);
  fail_unless (nth_param_allocator (query, 0) == NULL);
  gst_query_unref (query);

  /* Even a DMA-BUF pool offer does not give system memory our allocator. */
  query = gst_query_new_allocation (sys, TRUE);
  gst_query_add_allocation_pool (query, first, 6000, 4, 9);
  fail_unless (klass->decide_allocation (base, query));
  check_nth_pool (query, 0, first, 6000, 4, 9);
  fail_unless_equals_int (gst_query_get_n_allocation_params (query), 1);
  fail_unless (nth_param_allocator (query, 0) == NULL);
  gst_query_unref (query);
#if GST_CHECK_VERSION(1, 24, 0)
  {
    /* DMA_DRM memory is DMA memory: our pool and our allocator. */
    g_autoptr (GstCaps) drm = caps_from_string ("video/x-raw(memory:DMABuf),"
        "format=DMA_DRM,drm-format=NV12,width=64,height=48");

    query = gst_query_new_allocation (drm, TRUE);
    fail_unless (klass->decide_allocation (base, query));
    fail_unless_equals_int (gst_query_get_n_allocation_pools (query), 1);
    fail_unless_equals_int (gst_query_get_n_allocation_params (query), 1);
    fail_unless (nth_param_allocator (query, 0) == GST_ALLOCATOR (alloc));
    gst_query_unref (query);
  }
#endif

  /* Missing or unsupported caps are refused. */
  query = gst_query_new_allocation (NULL, TRUE);
  fail_if (klass->decide_allocation (base, query));
  gst_query_unref (query);
  query = gst_query_new_allocation (gray, TRUE);
  fail_if (klass->decide_allocation (base, query));
  gst_query_unref (query);
  gst_object_unref (plain);
  gst_object_unref (first);
  gst_object_unref (second);
  test_convert_clear (&test);

  {
    /* Without any allocator our pool cannot exist: refused. */
    FakeRga bare = {.available = TRUE};
    TestConvert none = test_convert_new (&bare);
    GstBaseTransform *element = GST_BASE_TRANSFORM (none.convert);

    query = gst_query_new_allocation (dma, TRUE);
    fail_if (without_descriptors (NULL,
            GST_BASE_TRANSFORM_GET_CLASS (element)->decide_allocation, element,
            query));
    fail_unless_equals_int (gst_query_get_n_allocation_pools (query), 0);
    gst_query_unref (query);
    test_convert_clear (&none);
  }
  gst_object_unref (heap);
  gst_object_unref (other);
}
GST_END_TEST;

/* A buffer from the pool the converter settles on when its peer offers a
 * DMA-BUF pool with this padding, as the MPP encoders do. */
static GstBuffer *
buffer_from_padded_offer (GstBaseTransform * base, const gchar * format,
    gboolean reads_meta, guint right, guint bottom)
{
  g_autofree gchar *string = g_strdup_printf ("video/x-raw(memory:DMABuf),%s,"
      "width=852,height=480", format);
  g_autoptr (GstCaps) caps = caps_from_string (string);
  g_autoptr (GstQuery) query = gst_query_new_allocation (caps, TRUE);
  GstAllocator *heap = g_object_new (test_dma_allocator_get_type (), NULL);
  GstBufferPool *peer = gst_video_buffer_pool_new (), *pool = NULL;
  GstStructure *config = gst_buffer_pool_get_config (peer);
  const guint size = 852 * 480 * 4;
  GstVideoAlignment padding;
  GstBuffer *buffer = NULL;

  gst_object_ref_sink (heap);
  gst_video_alignment_reset (&padding);
  padding.padding_right = right;
  padding.padding_bottom = bottom;
  gst_buffer_pool_config_set_params (config, caps, size, 0, 0);
  gst_buffer_pool_config_set_allocator (config, heap, NULL);
  gst_buffer_pool_config_add_option (config,
      GST_BUFFER_POOL_OPTION_VIDEO_ALIGNMENT);
  gst_buffer_pool_config_set_video_alignment (config, &padding);
  fail_unless (gst_buffer_pool_set_config (peer, config));
  gst_query_add_allocation_pool (query, peer, size, 2, 0);
  gst_query_add_allocation_param (query, heap, NULL);
  if (reads_meta)
    gst_query_add_allocation_meta (query, GST_VIDEO_META_API_TYPE, NULL);

  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->decide_allocation (base,
          query));
  gst_query_parse_nth_allocation_pool (query, 0, &pool, NULL, NULL, NULL);
  fail_unless (pool == peer);
  fail_unless (gst_buffer_pool_set_active (pool, TRUE));
  fail_unless_equals_int (gst_buffer_pool_acquire_buffer (pool, &buffer, NULL),
      GST_FLOW_OK);
  fail_unless (gst_buffer_pool_set_active (pool, FALSE));
  gst_object_unref (pool);
  gst_object_unref (peer);
  gst_object_unref (heap);
  return buffer;
}

GST_START_TEST (test_decide_allocation_applies_the_padding_a_peer_offers)
{
  /* 852 pixels are 12 short of a multiple of 16. The peer's padding is used
   * when it is enough and rounded up when it is not. */
  const struct
  {
    const gchar *format;
    guint right, bottom;
    gint stride, lines;
  } cases[] = {
    {"format=NV12", 12, 0, 864, 480},
    {"format=NV12", 12, 16, 864, 496},
    {"format=NV12", 44, 0, 896, 480},
    {"format=NV12", 4, 0, 864, 480},
    {"format=NV12", 0, 0, 864, 480},
    {"format=BGR", 1, 0, 864 * 3, 0},
  };
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBuffer *buffer;

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstVideoMeta *meta;

    buffer = buffer_from_padded_offer (base, cases[i].format, TRUE,
        cases[i].right, cases[i].bottom);
    meta = gst_buffer_get_video_meta (buffer);
    fail_unless (meta != NULL, "case %u has no layout", i);
    fail_unless_equals_int (meta->stride[0], cases[i].stride);
    if (cases[i].lines)
      fail_unless_equals_uint64 (meta->offset[1],
          (guint64) cases[i].stride * cases[i].lines);
    gst_buffer_unref (buffer);
  }

  /* A peer that cannot read the layout must not get a padded one. */
  buffer = buffer_from_padded_offer (base, "format=NV12", FALSE, 12, 0);
  fail_unless (gst_buffer_get_video_meta (buffer) == NULL);
  gst_buffer_unref (buffer);
#if GST_CHECK_VERSION(1, 24, 0)
  /* Before GStreamer 1.28 the layout of a DMA_DRM pool names no planes. */
  buffer = buffer_from_padded_offer (base, "format=DMA_DRM,drm-format=NV12",
      TRUE, 12, 0);
  fail_unless (gst_buffer_get_video_meta (buffer) == NULL);
  gst_buffer_unref (buffer);
#endif
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_propose_allocation_offers_aligned_pool_and_meta)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstCaps) caps = caps_from_string (
      "video/x-raw(memory:DMABuf),format=NV12,width=70,height=50");
  g_autoptr (GstCaps) gray = caps_from_string (
      "video/x-raw(memory:DMABuf),format=GRAY8,width=70,height=50");
  const GstStructure *params = NULL;
  GstBufferPool *pool = NULL;
  GstQuery *query;
  guint index, size, min, max, value;

  /* Rows and columns pad up to 16: 70x50 becomes 80x64. */
  query = gst_query_new_allocation (caps, TRUE);
  fail_unless (klass->propose_allocation (base, NULL, query));
  fail_unless (gst_query_find_allocation_meta (query, GST_VIDEO_META_API_TYPE,
          &index));
  gst_query_parse_nth_allocation_meta (query, index, &params);
  fail_unless (params != NULL);
  fail_unless (gst_structure_get_uint (params, "padding-top", &value) &&
      value == 0);
  fail_unless (gst_structure_get_uint (params, "padding-bottom", &value) &&
      value == 14);
  fail_unless (gst_structure_get_uint (params, "padding-left", &value) &&
      value == 0);
  fail_unless (gst_structure_get_uint (params, "padding-right", &value) &&
      value == 10);
  fail_unless_equals_int (gst_query_get_n_allocation_pools (query), 1);
  gst_query_parse_nth_allocation_pool (query, 0, &pool, &size, &min, &max);
  {
    GstStructure *config = gst_buffer_pool_get_config (pool);
    GstAllocator *pool_allocator = NULL;

    gst_buffer_pool_config_get_allocator (config, &pool_allocator, NULL);
    fail_unless (pool_allocator == GST_ALLOCATOR (alloc));
    gst_structure_free (config);
  }
  fail_unless_equals_int (size, 80 * 64 * 3 / 2);
  fail_unless_equals_int (min, 2);
  fail_unless_equals_int (max, 0);
  gst_clear_object (&pool);
  fail_unless_equals_int (gst_query_get_n_allocation_params (query), 1);
  fail_unless (nth_param_allocator (query, 0) == GST_ALLOCATOR (alloc));
  gst_query_unref (query);

  query = gst_query_new_allocation (NULL, TRUE);
  fail_if (klass->propose_allocation (base, NULL, query));
  gst_query_unref (query);
  query = gst_query_new_allocation (gray, TRUE);
  fail_if (klass->propose_allocation (base, NULL, query));
  gst_query_unref (query);
  test_convert_clear (&test);

  {
    /* Without an allocator only the meta is proposed, and the answer is the
     * parent's refusal. */
    FakeRga bare = {.available = TRUE};
    TestConvert none = test_convert_new (&bare);
    GstBaseTransform *element = GST_BASE_TRANSFORM (none.convert);

    query = gst_query_new_allocation (caps, TRUE);
    fail_if (without_descriptors (
            GST_BASE_TRANSFORM_GET_CLASS (element)->propose_allocation, NULL,
            element, query));
    fail_unless_equals_int (gst_query_get_n_allocation_pools (query), 0);
    fail_unless_equals_int (gst_query_get_n_allocation_params (query), 0);
    fail_unless (gst_query_find_allocation_meta (query, GST_VIDEO_META_API_TYPE,
            NULL));
    gst_query_unref (query);
    test_convert_clear (&none);
  }
}
GST_END_TEST;

static const GstStructure *
find_structure (GstCaps * caps, gboolean dmabuf, const gchar * format,
    const gchar * colorimetry)
{
  for (guint i = 0; i < gst_caps_get_size (caps); i++) {
    const GstStructure *s = gst_caps_get_structure (caps, i);
    gboolean has_dmabuf = gst_caps_features_contains (
        gst_caps_get_features (caps, i), GST_CAPS_FEATURE_MEMORY_DMABUF);

    if (has_dmabuf == dmabuf &&
        g_strcmp0 (gst_structure_get_string (s, "format"), format) == 0 &&
        g_strcmp0 (gst_structure_get_string (s, "colorimetry"), colorimetry) == 0)
      return s;
  }
  return NULL;
}

GST_START_TEST (test_transform_caps_per_input_identity_and_preference)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstCaps) input = caps_from_string (
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,"
      "colorimetry=bt709,framerate=30/1,pixel-aspect-ratio=4/3; "
      "video/x-raw,format=BGRA,width=64,height=48,colorimetry=sRGB,"
      "framerate=25/1");
  g_autoptr (GstCaps) filter = caps_from_string (
      "video/x-raw,format=BGRA; video/x-raw(memory:DMABuf),format=NV12");
  GstCaps *result;
  const GstStructure *s;
  gint n, d;

  for (guint direction = 0; direction < 2; direction++) {
    result = klass->transform_caps (base, direction ? GST_PAD_SRC : GST_PAD_SINK,
        input, NULL);
    /* First: the identity of the first input, on its own memory. */
    s = gst_caps_get_structure (result, 0);
    fail_unless (gst_caps_features_contains (gst_caps_get_features (result, 0),
            GST_CAPS_FEATURE_MEMORY_DMABUF));
    fail_unless_equals_string (gst_structure_get_string (s, "format"), "NV12");
    fail_unless_equals_string (gst_structure_get_string (s, "colorimetry"),
        "bt709");
    fail_unless (gst_structure_get_fraction (s, "framerate", &n, &d) &&
        n == 30 && d == 1);
    fail_unless (gst_structure_get_fraction (s, "pixel-aspect-ratio", &n, &d) &&
        n == 4 && d == 3);
    /* The second input has its identity on system memory. */
    s = find_structure (result, FALSE, "BGRA", "sRGB");
    fail_unless (s != NULL);
    fail_unless (gst_structure_get_fraction (s, "framerate", &n, &d) &&
        n == 25 && d == 1);
    fail_if (gst_structure_has_field (s, "pixel-aspect-ratio"));
    /* An identity never crosses memory kinds. */
    fail_unless (find_structure (result, FALSE, "NV12", "bt709") == NULL);
    fail_unless (find_structure (result, TRUE, "BGRA", "sRGB") == NULL);
    for (guint i = 0; i < gst_caps_get_size (result); i++)
      if (gst_structure_get_fraction (gst_caps_get_structure (result, i),
              "framerate", &n, &d) && n == 30)
        fail_unless (gst_structure_get_fraction (gst_caps_get_structure (result,
                    i), "pixel-aspect-ratio", &n, &d) && n == 4 && d == 3);
    gst_caps_unref (result);
  }
  {
    /* A complete input still keeps the unrestricted alternative after its
     * identity, and a system-memory input keeps its identity there. */
    g_autoptr (GstCaps) full = caps_from_string ("video/x-raw(memory:DMABuf),"
        "format=NV12,width=64,height=48,colorimetry=bt709,framerate=30/1,"
        "pixel-aspect-ratio=1/1,interlace-mode=progressive");
    g_autoptr (GstCaps) system = caps_from_string ("video/x-raw,format=BGRA,"
        "width=64,height=48,colorimetry=sRGB");

    result = klass->transform_caps (base, GST_PAD_SINK, full, NULL);
    fail_unless_equals_string (gst_structure_get_string (
            gst_caps_get_structure (result, 0), "colorimetry"), "bt709");
    s = gst_caps_get_structure (result, 1);
    fail_unless (gst_caps_features_contains (gst_caps_get_features (result, 1),
            GST_CAPS_FEATURE_MEMORY_DMABUF));
    fail_unless (gst_structure_get_string (s, "format") == NULL);
    fail_if (gst_structure_has_field (s, "colorimetry"));
    gst_caps_unref (result);
    result = klass->transform_caps (base, GST_PAD_SINK, system, NULL);
    fail_if (gst_caps_features_contains (gst_caps_get_features (result, 0),
            GST_CAPS_FEATURE_MEMORY_DMABUF));
    fail_unless_equals_string (gst_structure_get_string (
            gst_caps_get_structure (result, 0), "colorimetry"), "sRGB");
    gst_caps_unref (result);
  }
  /* A filter orders the answer. */
  result = klass->transform_caps (base, GST_PAD_SINK, input, filter);
  fail_unless_equals_string (gst_structure_get_string (
          gst_caps_get_structure (result, 0), "format"), "BGRA");
  /* The filter only orders and narrows the answer; it is still built from
   * the input, framerate included. */
  fail_unless (gst_structure_get_fraction (gst_caps_get_structure (result, 0),
          "framerate", &n, &d));
  gst_caps_unref (result);
#if GST_CHECK_VERSION(1, 24, 0)
  {
    /* Outside fit mode the DMA_DRM template still lists fourccs, so a fixed
     * DMA_DRM alternative, even one followed by others, has no same-kind
     * template and no identity: the next alternative's memory leads. */
    g_autoptr (GstCaps) drm = caps_from_string ("video/x-raw(memory:DMABuf),"
        "format=DMA_DRM,drm-format=NV12,width=64,height=48,colorimetry=bt709; "
        "video/x-raw,format=BGRA,width=64,height=48");

    result = klass->transform_caps (base, GST_PAD_SINK, drm, NULL);
    fail_if (gst_caps_features_contains (gst_caps_get_features (result, 0),
            GST_CAPS_FEATURE_MEMORY_DMABUF));
    for (guint i = 0; i < gst_caps_get_size (result); i++)
      fail_if (g_strcmp0 (gst_structure_get_string (gst_caps_get_structure
                  (result, i), "drm-format"), "NV12") == 0);
    gst_caps_unref (result);
  }
#endif
  test_convert_clear (&test);

  {
    /* Fit: an input with an unusable aspect ratio offers nothing, and no
     * input aspect ratio is carried over. */
    FakeRga fit_fake = {.available = TRUE};
    TestConvert fit = test_convert_new (&fit_fake);
    GstBaseTransform *fbase = GST_BASE_TRANSFORM (fit.convert);
    g_autoptr (GstCaps) zero = caps_from_string ("video/x-raw(memory:DMABuf),"
        "format=NV12,width=64,height=48,pixel-aspect-ratio=0/1");
    g_autoptr (GstCaps) wide = caps_from_string ("video/x-raw(memory:DMABuf),"
        "format=NV12,width=64,height=48,pixel-aspect-ratio=4/3");

    g_object_set (fit.convert, "fit", TRUE, NULL);
    result = GST_BASE_TRANSFORM_GET_CLASS (fbase)->transform_caps (fbase,
        GST_PAD_SINK, zero, NULL);
    fail_unless (gst_caps_is_empty (result));
    gst_caps_unref (result);
    result = GST_BASE_TRANSFORM_GET_CLASS (fbase)->transform_caps (fbase,
        GST_PAD_SINK, wide, NULL);
    fail_if (gst_caps_is_empty (result));
    for (guint i = 0; i < gst_caps_get_size (result); i++)
      fail_unless (gst_structure_get_fraction (gst_caps_get_structure (result,
                  i), "pixel-aspect-ratio", &n, &d) && n == 1 && d == 1);
    gst_caps_unref (result);
#if GST_CHECK_VERSION(1, 24, 0)
    {
      /* The DMA_DRM template still lists fourccs, yet a DMA_DRM input pairs
       * with it first: identity, then the fit DMA_DRM alternative. */
      g_autoptr (GstCaps) drm = caps_from_string ("video/x-raw(memory:DMABuf),"
          "format=DMA_DRM,drm-format=NV12,width=96,height=68,colorimetry=bt709");

      result = GST_BASE_TRANSFORM_GET_CLASS (fbase)->transform_caps (fbase,
          GST_PAD_SINK, drm, NULL);
      fail_unless (gst_caps_get_size (result) >= 2);
      s = gst_caps_get_structure (result, 0);
      fail_unless_equals_string (gst_structure_get_string (s, "drm-format"),
          "NV12");
      s = gst_caps_get_structure (result, 1);
      fail_unless_equals_string (gst_structure_get_string (s, "format"),
          "DMA_DRM");
      fail_unless (gst_structure_get_string (s, "drm-format") == NULL);
      gst_caps_unref (result);
    }
#endif
    test_convert_clear (&fit);
  }
}
GST_END_TEST;

static GstStructure *
fixate_with (GstRgaConvert * convert, GstPadDirection direction,
    const gchar * input, const gchar * other)
{
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (convert);
  g_autoptr (GstCaps) caps = caps_from_string (input);
  g_autoptr (GstCaps) fixed = klass->fixate_caps (GST_BASE_TRANSFORM (convert),
      direction, caps, caps_from_string (other));

  if (gst_caps_is_empty (fixed))
    return NULL;
  fail_unless (gst_caps_is_fixed (fixed));
  return gst_structure_copy (gst_caps_get_structure (fixed, 0));
}

static void
check_fixed_size (GstStructure * s, gint width, gint height)
{
  gint w = 0, h = 0;

  fail_unless (s != NULL);
  fail_unless (gst_structure_get_int (s, "width", &w));
  fail_unless (gst_structure_get_int (s, "height", &h));
  fail_unless_equals_int (w, width);
  fail_unless_equals_int (h, height);
  gst_structure_free (s);
}

GST_START_TEST (test_fixate_caps_crop_rotation_and_colorimetry)
{
  const gchar *in = "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,"
      "colorimetry=bt709";
  const gchar *any = "video/x-raw(memory:DMABuf),format={NV12,BGRA},"
      "width=[1,4096],height=[1,4096]";
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstStructure *s;

  /* Sink side: the crop sets the size, a zero crop size means the rest. */
  g_object_set (test.convert, "crop-x", 10u, "crop-y", 4u, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SINK, in, any), 54, 44);
  g_object_set (test.convert, "crop-x", 63u, "crop-y", 47u, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SINK, in, any), 1, 1);
  /* A crop origin outside the frame does not change the size. */
  g_object_set (test.convert, "crop-x", 64u, "crop-y", 48u, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SINK, in, any), 64, 48);
  g_object_set (test.convert, "crop-x", 2u, "crop-y", 6u, "crop-w", 20u,
      "crop-h", 10u, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SINK, in, any), 20, 10);
  /* Quarter turns swap the axes, a half turn does not. */
  g_object_set (test.convert, "rotation", 90, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SINK, in, any), 10, 20);
  g_object_set (test.convert, "rotation", 270, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SINK, in, any), 10, 20);
  g_object_set (test.convert, "rotation", 180, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SINK, in, any), 20, 10);
  /* Source side: no crop, only the turn. */
  g_object_set (test.convert, "rotation", 90, NULL);
  check_fixed_size (fixate_with (test.convert, GST_PAD_SRC, in, any), 48, 64);
  g_object_set (test.convert, "rotation", 0, "crop-x", 0u, "crop-y", 0u,
      "crop-w", 0u, "crop-h", 0u, NULL);

  /* The format follows the input; YUV keeps its colorimetry, RGB does not
   * take a YUV one, and an explicit output colorimetry stays. */
  s = fixate_with (test.convert, GST_PAD_SINK, in, any);
  fail_unless_equals_string (gst_structure_get_string (s, "format"), "NV12");
  fail_unless_equals_string (gst_structure_get_string (s, "colorimetry"),
      "bt709");
  gst_structure_free (s);
  s = fixate_with (test.convert, GST_PAD_SINK, in,
      "video/x-raw(memory:DMABuf),format=BGRA,width=[1,4096],height=[1,4096]");
  fail_if (gst_structure_has_field (s, "colorimetry"));
  gst_structure_free (s);
  s = fixate_with (test.convert, GST_PAD_SINK, in, "video/x-raw(memory:DMABuf),"
      "format=NV12,width=[1,4096],height=[1,4096],colorimetry=bt601");
  fail_unless_equals_string (gst_structure_get_string (s, "colorimetry"),
      "bt601");
  gst_structure_free (s);
#if GST_CHECK_VERSION(1, 24, 0)
  /* A DMA_DRM output takes the linear fourcc of the input. */
  s = fixate_with (test.convert, GST_PAD_SINK, in, "video/x-raw(memory:DMABuf),"
      "format=DMA_DRM,drm-format={NV12,NV16},width=[1,4096],height=[1,4096]");
  fail_unless_equals_string (gst_structure_get_string (s, "drm-format"), "NV12");
  gst_structure_free (s);

#endif
  test_convert_clear (&test);

  {
    /* Fit: an output fit cannot produce fixates to nothing. */
    FakeRga fit_fake = {.available = TRUE};
    TestConvert fit = test_convert_new (&fit_fake);

    g_object_set (fit.convert, "fit", TRUE, NULL);
    fail_unless (fixate_with (fit.convert, GST_PAD_SINK, in,
            "video/x-raw(memory:DMABuf),format=NV16,width=64,height=48") == NULL);
#if GST_CHECK_VERSION(1, 24, 0)
    /* Fit: a DMA_DRM output takes the input's fourcc even when it is not
     * the first offer, for YUV and for RGB. */
    s = fixate_with (fit.convert, GST_PAD_SINK, in, "video/x-raw(memory:DMABuf),"
        "format=DMA_DRM,drm-format={AR24,NV12},width=[1,4096],height=[1,4096]");
    fail_unless_equals_string (gst_structure_get_string (s, "drm-format"),
        "NV12");
    gst_structure_free (s);
    s = fixate_with (fit.convert, GST_PAD_SINK, "video/x-raw(memory:DMABuf),"
        "format=BGRA,width=64,height=48", "video/x-raw(memory:DMABuf),"
        "format=DMA_DRM,drm-format={NV12,AR24},width=[1,4096],height=[1,4096]");
    fail_unless_equals_string (gst_structure_get_string (s, "drm-format"),
        "AR24");
    gst_structure_free (s);
#endif
    test_convert_clear (&fit);
  }
}
GST_END_TEST;

GST_START_TEST (test_set_caps_and_unit_size_rules)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstBus) bus = gst_bus_new ();
  const gchar *nv12 = "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48";
  const gchar *canvas =
      "video/x-raw(memory:DMABuf),format=NV12,width=96,height=68";
  const struct {
    const gchar *in, *out;
    gboolean fit, accepted;
  } cases[] = {
    /* Fit: fixed caps, a usable input aspect ratio and a fit canvas only. */
    {nv12, canvas, TRUE, TRUE},
    {"video/x-raw(memory:DMABuf),format=NV12,width=[2,64],height=48", canvas,
        TRUE, FALSE},
    {nv12, "video/x-raw(memory:DMABuf),format=NV12,width=[68,96,2],height=68",
        TRUE, FALSE},
    {"video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,"
          "pixel-aspect-ratio=0/1", canvas, TRUE, FALSE},
    {nv12, "video/x-raw(memory:DMABuf),format=NV16,width=96,height=68", TRUE,
        FALSE},
    {nv12, nv12, TRUE, FALSE},
    {nv12, "video/x-raw(memory:DMABuf),format=NV16,width=64,height=48", FALSE,
        TRUE},
    {"video/x-raw(memory:DMABuf),format=GRAY8,width=64,height=48", nv12, FALSE,
        FALSE},
    {nv12, "video/x-raw(memory:DMABuf),format=GRAY8,width=64,height=48", FALSE,
        FALSE},
    {"video/x-raw(memory:DMABuf),format=NV12,height=48", nv12, FALSE, FALSE},
#if GST_CHECK_VERSION(1, 24, 0)
    {"video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=NV12,width=64,"
          "height=48", nv12, FALSE, TRUE},
    {"video/x-raw(memory:DMABuf),format=DMA_DRM,"
          "drm-format=NV12:0x0100000000000001,width=64,height=48", nv12, FALSE,
        FALSE},
#endif
  };
  gsize size = 0;

  gst_element_set_bus (GST_ELEMENT (base), bus);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    g_autoptr (GstCaps) in = caps_from_string (cases[i].in);
    g_autoptr (GstCaps) out = caps_from_string (cases[i].out);
    GstMessage *message;

    g_object_set (test.convert, "fit", cases[i].fit, NULL);
    fail_unless (klass->set_caps (base, in, out) == cases[i].accepted,
        "case %u", i);
    message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
    /* Only a format the element cannot describe is reported on the bus. */
    fail_unless ((message != NULL) == (!cases[i].accepted && !cases[i].fit),
        "case %u", i);
    if (message) {
      GError *error = NULL;

      gst_message_parse_error (message, &error, NULL);
      fail_unless (g_error_matches (error, GST_CORE_ERROR,
              GST_CORE_ERROR_NEGOTIATION));
      g_clear_error (&error);
      gst_message_unref (message);
    }
  }
  {
    g_autoptr (GstCaps) caps = caps_from_string (nv12);
    g_autoptr (GstCaps) gray = caps_from_string ("video/x-raw,format=GRAY8,"
        "width=64,height=48");

    fail_unless (klass->get_unit_size (base, caps, &size));
    fail_unless_equals_int (size, 64 * 48 * 3 / 2);
    size = 7;
    fail_if (klass->get_unit_size (base, gray, &size));
    fail_unless_equals_int (size, 7);
  }
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_caps_change_releases_cached_imports)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test;
  GstBuffer *in = new_nv12_buffer (TRUE, 64, 48, 64, 48);
  GstBuffer *out = standard_buffer (GST_VIDEO_FORMAT_BGRA, 64, 48);
  guint released;

  g_setenv ("GST_MPP_RGA_HANDLE_CACHE", "1", TRUE);
  test = test_convert_new (&fake);
  g_unsetenv ("GST_MPP_RGA_HANDLE_CACHE");
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=BGRA,width=64,height=48");
  cache_transform (&test, in, out);
  g_mutex_lock (&import_lock);
  released = release_calls;
  g_mutex_unlock (&import_lock);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=BGRA,width=64,height=48");
  g_mutex_lock (&import_lock);
  fail_unless_equals_int (release_calls - released, 2);
  g_mutex_unlock (&import_lock);
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_transform_before_caps_refuses_and_releases_the_lock)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstBus) bus = gst_bus_new ();
  GstBuffer *in = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GstBuffer *out = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  guint64 dropped = 0, rejected = 0;
  GstMessage *message;
  GError *error = NULL;

  gst_element_set_bus (GST_ELEMENT (base), bus);
  fail_unless_equals_int (klass->transform (base, in, out),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fake.process_calls, 0);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped,
      "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_uint64 (rejected, 0);
  message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
  fail_unless (message != NULL);
  gst_message_parse_error (message, &error, NULL);
  fail_unless (g_error_matches (error, GST_CORE_ERROR,
          GST_CORE_ERROR_NEGOTIATION));
  g_clear_error (&error);
  gst_message_unref (message);

  /* The element lock is free again: caps apply and the next frame runs. */
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48");
  fail_unless_equals_int (klass->transform (base, in, out), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
}
GST_END_TEST;

/* An NV12 64x48 frame RGA cannot address by one descriptor: split over two
 * memories, starting past the memory base, or without a descriptor. */
static GstBuffer *
unaddressable_buffer (guint kind)
{
  GstBuffer *buffer;

  if (kind == 0) {
    GstBuffer *other = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);

    buffer = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
    gst_buffer_append_memory (buffer, gst_buffer_get_memory (other, 0));
    gst_buffer_unref (other);
  } else if (kind == 1) {
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, 3072 };
    gint strides[GST_VIDEO_MAX_PLANES] = { 64, 64 };
    gsize offset = 0;

    buffer = new_video_buffer (TRUE, GST_VIDEO_FORMAT_NV12, 64, 48, 2, offsets,
        strides, 4608 + 64);
    gst_buffer_resize (buffer, 64, 4608);
    gst_memory_get_sizes (gst_buffer_peek_memory (buffer, 0), &offset, NULL);
    fail_unless_equals_uint64 (offset, 64);
  } else {
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, 3072 };
    gint strides[GST_VIDEO_MAX_PLANES] = { 64, 64 };
    GstAllocator *allocator = gst_dmabuf_allocator_new ();

    buffer = gst_buffer_new ();
    gst_buffer_append_memory (buffer, gst_dmabuf_allocator_alloc_with_flags
        (allocator, -1, 4608, GST_FD_MEMORY_FLAG_DONT_CLOSE));
    fail_unless (gst_is_dmabuf_memory (gst_buffer_peek_memory (buffer, 0)));
    fail_unless (gst_buffer_add_video_meta_full (buffer,
            GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_NV12, 64, 48, 2,
            offsets, strides) != NULL);
    gst_object_unref (allocator);
  }
  return buffer;
}

GST_START_TEST (test_frames_need_one_importable_dmabuf_each)
{
  const gchar *nv12 = "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48";

  for (guint kind = 0; kind < 3; kind++) {
    for (guint output_side = 0; output_side < 2; output_side++) {
      FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
      TestConvert test = test_convert_new (&fake);
      GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
      GstBuffer *odd = unaddressable_buffer (kind);
      GstBuffer *plain = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
      guint64 dropped = 0, rejected = 0;

      set_convert_caps (test.convert, nv12, nv12);
      fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform
          (base, output_side ? plain : odd, output_side ? odd : plain),
          GST_FLOW_NOT_NEGOTIATED);
      fail_unless_equals_int (fake.process_calls, 0);
      g_object_get (test.convert, "conversion-dropped-frames", &dropped,
          "layout-rejections", &rejected, NULL);
      fail_unless_equals_uint64 (dropped, 1);
      fail_unless_equals_uint64 (rejected, 0);
      gst_buffer_unref (odd);
      gst_buffer_unref (plain);
      test_convert_clear (&test);
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_usage_flags_for_each_turn_and_flip)
{
  const struct {
    gint rotation;
    gboolean hflip, vflip;
    gint usage;
  } cases[] = {
    {0, FALSE, FALSE, 0},
    {90, FALSE, FALSE, IM_HAL_TRANSFORM_ROT_90},
    {180, FALSE, FALSE, IM_HAL_TRANSFORM_ROT_180},
    {270, FALSE, FALSE, IM_HAL_TRANSFORM_ROT_270},
    {0, TRUE, FALSE, IM_HAL_TRANSFORM_FLIP_H},
    {0, FALSE, TRUE, IM_HAL_TRANSFORM_FLIP_V},
    {0, TRUE, TRUE, IM_HAL_TRANSFORM_FLIP_H_V},
    {180, TRUE, FALSE, IM_HAL_TRANSFORM_ROT_180 | IM_HAL_TRANSFORM_FLIP_H},
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    gboolean turn = cases[i].rotation == 90 || cases[i].rotation == 270;
    g_autofree gchar *out_caps = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=BGRA,width=%d,height=%d", turn ? 48 : 64, turn ? 64 : 48);
    GstBuffer *in = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
    GstBuffer *out = standard_buffer (GST_VIDEO_FORMAT_BGRA, turn ? 48 : 64,
        turn ? 64 : 48);

    g_object_set (test.convert, "rotation", cases[i].rotation, "hflip",
        cases[i].hflip, "vflip", cases[i].vflip, NULL);
    set_convert_caps (test.convert,
        "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48", out_caps);
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform
        (base, in, out), GST_FLOW_OK);
    fail_unless_equals_int (fake.process_calls, 1);
    fail_unless_equals_int (fake.last_request.usage, cases[i].usage);
    gst_buffer_unref (in);
    gst_buffer_unref (out);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

/* Fake monotonic clock. While a scenario turns it on, the converter's
 * g_get_monotonic_time calls (it is linked into this executable) read a
 * clock that only moves when the test moves it or when the watched fence
 * descriptor is polled, so deadlines and ages are exact, not timed. Each
 * poll of that descriptor is recorded with its timeout and answered at once
 * with the descriptor's real readiness. Other polls pass through. Only the
 * thread that started the fake clock sees it. */
static GMutex fake_clock_lock;
static gboolean fake_clock_on;
static gint64 fake_clock_now;
static gint64 fake_clock_step;
static gint fake_clock_fence = -1;
static guint fake_clock_polls;
static gint fake_clock_timeouts[2048];
static guint fake_clock_flush_at;
static GstBaseTransform *fake_clock_flush_target;
/* The first fake_clock_eintr polls of the watched descriptor fail with
 * EINTR; nonzero fake_clock_revents is reported instead of the real one. */
static guint fake_clock_eintr;
static gshort fake_clock_revents;
/* Nonzero: every read of the fake clock moves it on by this much. */
static gint64 fake_clock_tick;
/* Only the thread that started the fake clock sees it. */
static GThread *fake_clock_thread;

gint64
g_get_monotonic_time (void)
{
  struct timespec ts;
  gint64 now = -1;

  g_mutex_lock (&fake_clock_lock);
  if (fake_clock_on && g_thread_self () == fake_clock_thread) {
    now = fake_clock_now;
    fake_clock_now += fake_clock_tick;
  }
  g_mutex_unlock (&fake_clock_lock);
  if (now >= 0)
    return now;
  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (gint64) ts.tv_sec * G_USEC_PER_SEC + ts.tv_nsec / 1000;
}

int
poll (struct pollfd *fds, nfds_t nfds, int timeout)
{
  struct timespec ts = { timeout / 1000, (timeout % 1000) * 1000000 };
  gboolean watched;
  guint count = 0;

  g_mutex_lock (&fake_clock_lock);
  watched = fake_clock_on && nfds == 1 && fds[0].fd == fake_clock_fence &&
      g_thread_self () == fake_clock_thread;
  if (watched) {
    if (fake_clock_polls < G_N_ELEMENTS (fake_clock_timeouts))
      fake_clock_timeouts[fake_clock_polls] = timeout;
    count = ++fake_clock_polls;
    fake_clock_now += fake_clock_step;
    ts.tv_sec = ts.tv_nsec = 0;
  }
  g_mutex_unlock (&fake_clock_lock);
  if (watched && count == fake_clock_flush_at)
    inject_flush_pair (fake_clock_flush_target);
  if (watched && count <= fake_clock_eintr) {
    errno = EINTR;
    return -1;
  }
  /* A stale EINTR survives exactly one later poll, like a real errno. */
  if (watched && count > fake_clock_eintr + 1)
    errno = 0;
  if (watched && fake_clock_revents) {
    fds[0].revents = fake_clock_revents;
    return 1;
  }
  return syscall (SYS_ppoll, fds, nfds, timeout < 0 && !watched ? NULL : &ts,
      NULL, (size_t) 8);
}

static void
fake_clock_start (gint64 now, gint fence, gint64 step)
{
  g_mutex_lock (&fake_clock_lock);
  fake_clock_on = TRUE;
  fake_clock_thread = g_thread_self ();
  fake_clock_now = now;
  fake_clock_fence = fence;
  fake_clock_step = step;
  fake_clock_polls = 0;
  fake_clock_flush_at = 0;
  fake_clock_flush_target = NULL;
  fake_clock_eintr = 0;
  fake_clock_revents = 0;
  fake_clock_tick = 0;
  g_mutex_unlock (&fake_clock_lock);
}

static void
fake_clock_set (gint64 now)
{
  g_mutex_lock (&fake_clock_lock);
  fake_clock_now = now;
  g_mutex_unlock (&fake_clock_lock);
}

static void
fake_clock_stop (void)
{
  g_mutex_lock (&fake_clock_lock);
  fake_clock_on = FALSE;
  fake_clock_fence = -1;
  g_mutex_unlock (&fake_clock_lock);
}

static guint
error_messages (GstBus * bus)
{
  guint count = 0;
  GstMessage *message;

  while ((message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR))) {
    count++;
    gst_message_unref (message);
  }
  return count;
}

GST_START_TEST (test_fence_wait_polls_every_10_ms_until_exactly_the_timeout)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBus) bus = gst_bus_new ();
  gint stuck = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  gint done = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  GstBuffer *out = NULL;
  guint64 dropped = 0, signal = 1;

  fail_unless (stuck >= 0 && done >= 0);
  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (test.convert, "async-depth", 1, NULL);
  /* Every poll of the stuck fence moves the clock 100 us: the 100 ms wait
   * is exactly 1000 polls of 10 ms, then the reap checks it without
   * waiting. A timed-out wait drops the frame quietly. */
  fake_clock_start (G_USEC_PER_SEC, stuck, 100);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48), stuck, &out),
      GST_FLOW_OK);
  fail_unless (out == NULL);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48), done, &out),
      GST_FLOW_OK);
  fail_unless (out == NULL);
  fake_clock_stop ();
  fail_unless_equals_int (fake_clock_polls, 1001);
  for (guint i = 0; i < 1000; i++)
    fail_unless_equals_int (fake_clock_timeouts[i], 10);
  fail_unless_equals_int (fake_clock_timeouts[1000], 0);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_int (error_messages (bus), 0);
  fail_unless_equals_int (write (stuck, &signal, sizeof signal), sizeof signal);
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  fail_unless (fcntl (stuck, F_GETFD) == -1 && errno == EBADF);
  fail_unless (fcntl (done, F_GETFD) == -1 && errno == EBADF);
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_flush_during_a_fence_wait_ends_the_wait_at_once)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  gint stuck = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  gint done = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  GstBuffer *out = NULL;
  guint waits = 0;
  guint64 signal = 1;

  fail_unless (stuck >= 0 && done >= 0);
  g_object_set (test.convert, "async-depth", 1, NULL);
  fake_clock_start (G_USEC_PER_SEC, stuck, 100);
  fake_clock_flush_at = 5;
  fake_clock_flush_target = base;
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48), stuck, &out),
      GST_FLOW_OK);
  /* A complete FLUSH_START/FLUSH_STOP during the fifth poll: the wait ends
   * with FLUSHING after that poll, even though flushing is over again. */
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48), done, &out),
      GST_FLOW_FLUSHING);
  fail_unless (out == NULL);
  fake_clock_stop ();
  for (guint i = 0; i < MIN (fake_clock_polls, 2048); i++)
    waits += fake_clock_timeouts[i] == 10;
  fail_unless_equals_int (waits, 5);
  fail_unless_equals_int (write (stuck, &signal, sizeof signal), sizeof signal);
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  fail_unless (fcntl (stuck, F_GETFD) == -1 && errno == EBADF);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_quarantine_report_after_exactly_two_seconds_once_per_start)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstBus) bus = gst_bus_new ();
  GstBuffer *out = NULL;
  guint64 signal = 1;

  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (test.convert, "async-depth", 1, NULL);
  for (guint round = 0; round < 2; round++) {
    gint fence = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
    gint64 submitted = (round + 1) * 100 * G_USEC_PER_SEC;

    fail_unless (fence >= 0);
    fail_unless (klass->start (base));
    /* A frame submitted at a known time is flushed into quarantine. */
    fake_clock_start (submitted, fence, 0);
    fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
            standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48), fence, &out),
        GST_FLOW_OK);
    inject_flush_pair (base);
    fake_clock_set (submitted + 2 * G_USEC_PER_SEC - 1);
    fail_unless_equals_int (klass->generate_output (base, &out), GST_FLOW_OK);
    fail_unless_equals_int (error_messages (bus), 0);
    fake_clock_set (submitted + 2 * G_USEC_PER_SEC);
    fail_unless_equals_int (klass->generate_output (base, &out), GST_FLOW_OK);
    fail_unless_equals_int (error_messages (bus), 1);
    fake_clock_set (submitted + 60 * G_USEC_PER_SEC);
    fail_unless_equals_int (klass->generate_output (base, &out), GST_FLOW_OK);
    fail_unless_equals_int (error_messages (bus), 0);
    fake_clock_stop ();
    fail_unless_equals_int (write (fence, &signal, sizeof signal),
        sizeof signal);
    fail_unless (klass->stop (base));
    fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);
  }
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  test_convert_clear (&test);
}
GST_END_TEST;

typedef struct
{
  GMutex lock;
  GCond cond;
  gboolean entered, resume;
  gint fence;
} HeldAsync;

static gboolean
held_async_supported (gpointer data)
{
  (void) data;
  return TRUE;
}

/* Hands out an unsignalled fence, then holds the submission until the test
 * resumes it. */
static gint
held_async_process (const GstMppRgaIm2dRequest * request,
    gint * release_fence_fd, gpointer data)
{
  HeldAsync *held = data;

  (void) request;
  *release_fence_fd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  fail_unless (*release_fence_fd >= 0);
  g_mutex_lock (&held->lock);
  held->fence = *release_fence_fd;
  held->entered = TRUE;
  g_cond_broadcast (&held->cond);
  while (!held->resume)
    g_cond_wait (&held->cond, &held->lock);
  g_mutex_unlock (&held->lock);
  return IM_STATUS_SUCCESS;
}

GST_START_TEST (test_frame_flushed_before_its_submission_returns_keeps_its_fence)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  HeldAsync held = {.fence = -1 };
  GstMppRgaBackendOps ops = fake_ops;
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  EscapedSubmit submit = { base,
    standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48),
    standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48)
  };
  GThread *thread;
  gint destroyed = 0;
  guint64 signal = 1;

  g_mutex_init (&held.lock);
  g_cond_init (&held.cond);
  ops.probe = cache_probe;
  ops.async_supported = held_async_supported;
  ops.process_async = held_async_process;
  gst_mpp_rga_backend_free (test.backend);
  test.backend = gst_mpp_rga_backend_new (&ops, &held);
  gst_rga_convert_set_backend_for_test (test.convert, test.backend);
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48");
  gst_mini_object_weak_ref (GST_MINI_OBJECT (submit.output),
      escaped_buffer_destroyed, &destroyed);
  thread = g_thread_new ("held-async", escaped_submit_thread, &submit);
  g_mutex_lock (&held.lock);
  while (!held.entered)
    g_cond_wait (&held.cond, &held.lock);
  g_mutex_unlock (&held.lock);
  /* The frame is pending but its submission has not returned: the flush
   * moves it to quarantine and the FLUSH_STOP reap must keep it. */
  inject_flush_pair (base);
  g_mutex_lock (&held.lock);
  held.resume = TRUE;
  g_cond_broadcast (&held.cond);
  g_mutex_unlock (&held.lock);
  fail_unless_equals_int (GPOINTER_TO_INT (g_thread_join (thread)),
      GST_FLOW_FLUSHING);
  gst_buffer_unref (submit.output);
  /* The submission returned an unsignalled fence: the frame still owns the
   * output and the fence, through any number of reaps. */
  inject_flush_pair (base);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 0);
  fail_unless (fcntl (held.fence, F_GETFD) >= 0);
  fail_unless_equals_int (write (held.fence, &signal, sizeof signal),
      sizeof signal);
  inject_flush_pair (base);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 1);
  fail_unless (fcntl (held.fence, F_GETFD) == -1 && errno == EBADF);
  gst_buffer_unref (submit.input);
  test_convert_clear (&test);
  g_mutex_clear (&held.lock);
  g_cond_clear (&held.cond);
}
GST_END_TEST;

GST_START_TEST (test_cache_busy_import_is_not_reused_after_invalidation)
{
  FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .unsignalled = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *later = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  guint src;
  guint64 signal = 1;

  g_object_set (test.convert, "async-depth", 1, NULL);
  cache_transform (&test, input, output);
  src = fake.last_request.src_handle;
  fail_unless (src != 0);
  /* The in-flight lease outlives a flush; new caps retire its entry, so the
   * same input is imported afresh while the old lease stays alive. */
  inject_flush_pair (base);
  g_object_set (test.convert, "async-depth", 0, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  cache_transform (&test, input, later);
  fail_unless (fake.last_request.src_handle != 0);
  fail_unless (fake.last_request.src_handle != src);
  fail_unless (imported_fds[src] >= 0);
  fail_unless_equals_int (write (fake.fences[0], &signal, sizeof signal),
      sizeof signal);
  fail_unless (klass->stop (base));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (import_calls, release_calls);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  gst_buffer_unref (later);
}
GST_END_TEST;

GST_START_TEST (test_cache_full_of_leases_falls_back_to_descriptors)
{
  FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .unsignalled = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  guint64 signal = 1;

  /* Sixteen quarantined frames hold 32 leases, the whole cache. */
  g_object_set (test.convert, "async-depth", 1, NULL);
  for (guint i = 0; i < 16; i++) {
    GstBuffer *in = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GstBuffer *out = new_nv12_buffer (TRUE, 320, 240, 320, 240);

    cache_transform (&test, in, out);
    fail_unless (fake.last_request.src_handle != 0);
    inject_flush_pair (base);
    gst_buffer_unref (in);
    gst_buffer_unref (out);
  }
  fail_unless_equals_int (outstanding_imports, 32);
  /* Nothing can be evicted: the next frame uses descriptors on both sides. */
  g_object_set (test.convert, "async-depth", 0, NULL);
  cache_transform (&test, input, output);
  fail_unless_equals_int (fake.last_request.src_handle, 0);
  fail_unless_equals_int (fake.last_request.dst_handle, 0);
  fail_unless_equals_int (outstanding_imports, 32);
  for (guint i = 0; i < 16; i++)
    fail_unless_equals_int (write (fake.fences[i], &signal, sizeof signal),
        sizeof signal);
  fail_unless (klass->stop (base));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (import_calls, release_calls);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_imports_a_private_duplicate_even_at_descriptor_zero)
{
  FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gint input_fd = buffer_fd (input);
  gint saved = fcntl (0, F_DUPFD_CLOEXEC, 3);
  guint src, dst;

  /* With descriptor 0 free, the duplicate of the input takes it: it is
   * still a valid descriptor and is imported, not the input's own. */
  fail_unless (saved >= 3);
  fail_unless_equals_int (close (0), 0);
  cache_transform (&test, input, output);
  src = fake.last_request.src_handle;
  dst = fake.last_request.dst_handle;
  fail_unless (src != 0 && dst != 0);
  fail_unless_equals_int (imported_numbers[src], 0);
  fail_unless (imported_numbers[dst] != buffer_fd (output));
  fail_unless (imported_numbers[dst] != input_fd);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  /* Releasing the import closed the duplicate on 0. */
  fail_unless (fcntl (0, F_GETFD) == -1 && errno == EBADF);
  fail_unless_equals_int (dup2 (saved, 0), 0);
  fail_unless_equals_int (close (saved), 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_duplicate_failure_falls_back_to_descriptors)
{
  FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  struct rlimit original, limited;
  gint lowest = dup (0);

  /* No descriptor number below the limit is free, so no duplicate. */
  fail_unless (lowest >= 0);
  fail_unless_equals_int (close (lowest), 0);
  fail_unless_equals_int (getrlimit (RLIMIT_NOFILE, &original), 0);
  limited = original;
  limited.rlim_cur = lowest;
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &limited), 0);
  cache_transform (&test, input, output);
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &original), 0);
  fail_unless_equals_int (fake.process_calls, 1);
  fail_unless_equals_int (fake.last_request.src_handle, 0);
  fail_unless_equals_int (fake.last_request.dst_handle, 0);
  fail_unless_equals_int (import_calls, 0);
  test_convert_clear (&test);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_survives_a_restart)
{
  FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS };
  TestConvert test = cache_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gboolean hflip = FALSE, vflip = FALSE;

  g_object_set (test.convert, "hflip", TRUE, "vflip", TRUE, NULL);
  fail_unless (klass->stop (base));
  fail_unless (klass->start (base));
  /* A restart keeps the configuration: flips and the handle cache. */
  g_object_get (test.convert, "hflip", &hflip, "vflip", &vflip, NULL);
  fail_unless (hflip && vflip);
  cache_transform (&test, input, output);
  fail_unless (fake.last_request.src_handle != 0);
  fail_unless (fake.last_request.dst_handle != 0);
  fail_unless_equals_int (fake.last_request.usage, IM_HAL_TRANSFORM_FLIP_H_V);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_debug_staging_without_an_allocator_refuses)
{
  for (guint output_side = 0; output_side < 2; output_side++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBuffer *system = gst_buffer_new_allocate (NULL, 4608, NULL);
    GstBuffer *dma = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
    guint64 dropped = 0, fallback = 0;
    struct rlimit original, limited;
    GstFlowReturn flow;

    g_setenv ("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
    set_convert_caps (test.convert,
        "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
        "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48");
    /* No descriptor can be opened, so no dma-heap allocator exists. */
    fail_unless_equals_int (getrlimit (RLIMIT_NOFILE, &original), 0);
    limited = original;
    limited.rlim_cur = 0;
    fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &limited), 0);
    flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
        output_side ? dma : system, output_side ? system : dma);
    fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &original), 0);
    g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
    fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (fake.process_calls, 0);
    g_object_get (test.convert, "conversion-dropped-frames", &dropped,
        "conversion-fallback-frames", &fallback, NULL);
    fail_unless_equals_uint64 (dropped, 1);
    fail_unless_equals_uint64 (fallback, 0);
    gst_buffer_unref (system);
    gst_buffer_unref (dma);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

static void
format_every_message (GstDebugCategory * category, GstDebugLevel level,
    const gchar * file, const gchar * function, gint line, GObject * object,
    GstDebugMessage * message, gpointer data)
{
  (void) category;
  (void) level;
  (void) file;
  (void) function;
  (void) line;
  (void) object;
  (void) data;
  fail_unless (gst_debug_message_get (message) != NULL);
}

GST_START_TEST (test_negotiation_debug_log_formats_live_caps)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstCaps) caps = caps_from_string ("video/x-raw(memory:DMABuf),"
      "format=NV12,width=96,height=68,colorimetry=bt709");
  g_autoptr (GstCaps) filter = caps_from_string ("video/x-raw,format=BGRA");
  gboolean active = gst_debug_is_active ();

  /* Every rgaconvert debug line is formatted, caps included. */
  gst_debug_set_active (TRUE);
  gst_debug_remove_log_function (gst_debug_log_default);
  gst_debug_add_log_function (format_every_message, NULL, NULL);
  gst_debug_set_threshold_for_name ("rgaconvert", GST_LEVEL_DEBUG);
  for (guint fit = 0; fit < 2; fit++) {
    g_object_set (test.convert, "fit", fit, NULL);
    for (guint direction = 0; direction < 2; direction++) {
      gst_caps_unref (klass->transform_caps (base,
              direction ? GST_PAD_SRC : GST_PAD_SINK, caps, NULL));
      gst_caps_unref (klass->transform_caps (base,
              direction ? GST_PAD_SRC : GST_PAD_SINK, caps, filter));
    }
  }
  gst_debug_unset_threshold_for_name ("rgaconvert");
  gst_debug_remove_log_function (format_every_message);
  gst_debug_add_log_function (gst_debug_log_default, NULL, NULL);
  gst_debug_set_active (active);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_backend_probe_accepts_descriptor_zero)
{
  GstMppRgaDriverVersion version;
  gint saved = fcntl (0, F_DUPFD_CLOEXEC, 3);
  gint error = -1;

  /* With descriptor 0 free the device opens there, and is still used. */
  fake_device_fd = eventfd (0, EFD_CLOEXEC);
  fail_unless (fake_device_fd >= 0 && saved >= 3);
  fake_device_version = (GstMppRgaDriverVersion) {1, 3, 11, "1.3.11"};
  fail_unless_equals_int (close (0), 0);
  fail_unless (gst_mpp_rga_real_probe (NULL, &version, &error));
  fail_unless_equals_int (error, 0);
  fail_unless_equals_int (version.minor, 3);
  /* The probe closed its descriptor again. */
  fail_unless (fcntl (0, F_GETFD) == -1 && errno == EBADF);
  fail_unless_equals_int (dup2 (saved, 0), 0);
  fail_unless_equals_int (close (saved), 0);
  close (fake_device_fd);
  fake_device_fd = -1;
}
GST_END_TEST;

GST_START_TEST (test_property_values_are_kept_apart)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GObject *object = G_OBJECT (test.convert);
  GObjectClass *klass = G_OBJECT_GET_CLASS (object);
  GParamSpec *pspec = g_object_class_find_property (klass, "crop-x");
  GValue value = G_VALUE_INIT;
  guint x = 0, y = 0, w = 0, h = 0, core = 0;
  gint priority = 0;
  gboolean fit = FALSE;

  /* Every numeric property keeps its own value. */
  g_object_set (object, "crop-x", 10u, "crop-y", 12u, "crop-w", 14u,
      "crop-h", 16u, "core-mask", GST_RGA_CORE_RGA2, "priority", 3, NULL);
  g_object_get (object, "crop-x", &x, "crop-y", &y, "crop-w", &w,
      "crop-h", &h, "core-mask", &core, "priority", &priority, NULL);
  fail_unless_equals_int (x, 10);
  fail_unless_equals_int (y, 12);
  fail_unless_equals_int (w, 14);
  fail_unless_equals_int (h, 16);
  fail_unless_equals_int (core, GST_RGA_CORE_RGA2);
  fail_unless_equals_int (priority, 3);

  /* An unknown property id warns and leaves the element usable. */
  g_value_init (&value, G_TYPE_UINT);
  ASSERT_WARNING (klass->set_property (object, 999, &value, pspec));
  ASSERT_WARNING (klass->get_property (object, 999, &value, pspec));
  g_value_unset (&value);
  g_object_set (object, "crop-x", 20u, NULL);
  g_object_get (object, "crop-x", &x, NULL);
  fail_unless_equals_int (x, 20);

  /* Fit may change while neither the current nor a pending state is past
   * READY, including a pending READY or NULL. */
  for (guint i = 0; i < 3; i++) {
    const GstState pending[] = { GST_STATE_READY, GST_STATE_NULL,
      GST_STATE_PAUSED };

    GST_OBJECT_LOCK (object);
    GST_STATE_PENDING (test.convert) = pending[i];
    GST_OBJECT_UNLOCK (object);
    g_object_set (object, "fit", !fit, NULL);
    g_object_get (object, "fit", &fit, NULL);
    fail_unless_equals_int (fit, i == 0);
  }
  GST_OBJECT_LOCK (object);
  GST_STATE_PENDING (test.convert) = GST_STATE_VOID_PENDING;
  GST_OBJECT_UNLOCK (object);
  test_convert_clear (&test);
}
GST_END_TEST;

static gboolean
answer_latency_and_custom (GstPad * pad, GstObject * parent, GstQuery * query)
{
  if (GST_QUERY_TYPE (query) == GST_QUERY_CUSTOM)
    return TRUE;
  return answer_latency (pad, parent, query);
}

GST_START_TEST (test_latency_query_scales_depth_and_honours_direction)
{
  FakeRga fake = {.available = TRUE, .async_supported = TRUE,
    .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstPad *upstream = gst_pad_new ("upstream", GST_PAD_SRC);
  GstPad *downstream = gst_pad_new ("downstream", GST_PAD_SINK);
  GstPad *sink = GST_BASE_TRANSFORM_SINK_PAD (test.convert);
  GstPad *src = GST_BASE_TRANSFORM_SRC_PAD (test.convert);
  GstClockTime min = 0, max = 0;
  const gchar *nv12 = "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48";
  g_autofree gchar *at1 = g_strconcat (nv12, ",framerate=1/1", NULL);
  g_autofree gchar *fast = g_strconcat (nv12, ",framerate=1000000000/1", NULL);
  g_autofree gchar *at30 = g_strconcat (nv12, ",framerate=30/1", NULL);
  GstQuery *query;
  gboolean live;

  gst_pad_set_query_function (upstream, answer_latency_and_custom);
  gst_pad_set_query_function (downstream, answer_latency);
  fail_unless_equals_int (gst_pad_link (upstream, sink), GST_PAD_LINK_OK);
  fail_unless_equals_int (gst_pad_link (src, downstream), GST_PAD_LINK_OK);
  gst_pad_set_active (upstream, TRUE);
  gst_pad_set_active (downstream, TRUE);
  upstream_answers = TRUE;
  upstream_min = 10 * GST_MSECOND;
  upstream_max = 100 * GST_MSECOND;

  /* A one-second frame, and a one-nanosecond frame. */
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert, at1, at1);
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND + GST_SECOND);
  fail_unless_equals_uint64 (max, 100 * GST_MSECOND + GST_SECOND);
  set_convert_caps (test.convert, fast, fast);
  fail_unless (query_latency (test.convert, &min, &max));
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND + 1);
  set_convert_caps (test.convert, at30, at30);

  /* A latency query travelling upstream gets nothing added here. */
  query = gst_query_new_latency ();
  fail_unless (klass->query (base, GST_PAD_SINK, query));
  gst_query_parse_latency (query, &live, &min, &max);
  fail_unless_equals_uint64 (min, 10 * GST_MSECOND);
  fail_unless_equals_uint64 (max, 100 * GST_MSECOND);
  gst_query_unref (query);
  /* Any other query is answered by the peer without latency fields. */
  query = gst_query_new_custom (GST_QUERY_CUSTOM,
      gst_structure_new_empty ("rgaconvert-test"));
  fail_unless (klass->query (base, GST_PAD_SRC, query));
  fail_if (gst_structure_has_field (gst_query_get_structure (query),
          "min-latency"));
  gst_query_unref (query);

  gst_pad_set_active (upstream, FALSE);
  gst_pad_set_active (downstream, FALSE);
  gst_pad_unlink (upstream, sink);
  gst_pad_unlink (src, downstream);
  gst_object_unref (upstream);
  gst_object_unref (downstream);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_pause_keeps_the_pending_frame_for_eos)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstElement *element = GST_ELEMENT (test.convert);
  GstHarness *h;

  gst_object_ref_sink (test.convert);
  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  g_object_set (test.convert, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (element, "sink", "src");
  gst_harness_set_propose_allocator (h, allocator, NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1");
  fail_unless_equals_int (gst_harness_push (h,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48)), GST_FLOW_OK);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
  /* Pausing and resuming keeps the converted frame; EOS pushes it. */
  fail_unless_equals_int (gst_element_set_state (element, GST_STATE_PAUSED),
      GST_STATE_CHANGE_SUCCESS);
  fail_unless_equals_int (gst_element_set_state (element, GST_STATE_PLAYING),
      GST_STATE_CHANGE_SUCCESS);
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  gst_harness_teardown (h);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_backend_refuses_missing_arguments)
{
  FakeRga fake = {.available = TRUE, .async_supported = TRUE,
    .async_result = IM_STATUS_SUCCESS};
  GstMppRgaBackend *backend = gst_mpp_rga_backend_new (&fake_ops, &fake);
  GstMppRgaIm2dRequest request = { 0, };
  GstMppRgaResult result = GST_MPP_RGA_SUCCESS;
  gboolean ok = TRUE;
  gint fence = 5;

  ASSERT_CRITICAL (ok = gst_mpp_rga_backend_init (NULL));
  fail_if (ok);
  ok = TRUE;
  ASSERT_CRITICAL (ok = gst_mpp_rga_backend_supports_async (NULL));
  fail_if (ok);
  ASSERT_CRITICAL (result = gst_mpp_rga_backend_blit (NULL,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
          NULL, NULL));
  fail_unless_equals_int (result, GST_MPP_RGA_UNAVAILABLE);
  ASSERT_CRITICAL (result = gst_mpp_rga_backend_process (NULL,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
          &request));
  fail_unless_equals_int (result, GST_MPP_RGA_UNAVAILABLE);
  ASSERT_CRITICAL (result = gst_mpp_rga_backend_process (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
          NULL));
  fail_unless_equals_int (result, GST_MPP_RGA_LAYOUT_REJECTED);
  ASSERT_CRITICAL (result = gst_mpp_rga_backend_process_async (NULL,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
          &request, &fence));
  fail_unless_equals_int (result, GST_MPP_RGA_UNAVAILABLE);
  ASSERT_CRITICAL (result = gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
          NULL, &fence));
  fail_unless_equals_int (result, GST_MPP_RGA_LAYOUT_REJECTED);
  ASSERT_CRITICAL (result = gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12,
          &request, NULL));
  fail_unless_equals_int (result, GST_MPP_RGA_LAYOUT_REJECTED);
  fail_unless_equals_int (fence, 5);
  fail_unless_equals_int (fake.process_calls, 0);
  fail_unless_equals_int (fake.process_async_calls, 0);
  gst_mpp_rga_backend_free (backend);
}
GST_END_TEST;

GST_START_TEST (test_backend_async_results_capability_and_demotion)
{
  GstMppRgaIm2dRequest request = { 0, };
  GstMppRgaBackendOps ops;
  GstMppRgaBackend *backend;
  gint fence;

  {
    /* An unavailable device gets no submission and no fence. */
    FakeRga gone = {.available = FALSE, .async_supported = TRUE};

    backend = gst_mpp_rga_backend_new (&fake_ops, &gone);
    fence = 5;
    fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12,
            GST_VIDEO_FORMAT_NV12, &request, &fence), GST_MPP_RGA_UNAVAILABLE);
    fail_unless_equals_int (fence, -1);
    fail_unless_equals_int (gone.process_async_calls, 0);
    gst_mpp_rga_backend_free (backend);
  }
  {
    /* A failure without a fence keeps the empty slot. A success without
     * one, NOERROR included, is a missing fence. */
    FakeRga fake = {.available = TRUE, .async_supported = TRUE,
      .missing_fence = TRUE, .async_result = IM_STATUS_FAILED};

    backend = gst_mpp_rga_backend_new (&fake_ops, &fake);
    fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12,
            GST_VIDEO_FORMAT_NV12, &request, &fence), GST_MPP_RGA_BLIT_FAILED);
    fail_unless_equals_int (fence, -1);
    fake.async_result = IM_STATUS_NOERROR;
    fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12,
            GST_VIDEO_FORMAT_NV12, &request, &fence), GST_MPP_RGA_BLIT_FAILED);
    fail_unless_equals_int (fence, GST_MPP_RGA_FENCE_MISSING);
    gst_mpp_rga_backend_free (backend);
  }
  {
    /* Asynchronous submission needs both operations. */
    FakeRga fake = {.available = TRUE, .async_supported = TRUE};

    ops = fake_ops;
    ops.async_supported = NULL;
    backend = gst_mpp_rga_backend_new (&ops, &fake);
    fail_if (gst_mpp_rga_backend_supports_async (backend));
    gst_mpp_rga_backend_free (backend);
    ops = fake_ops;
    ops.process_async = NULL;
    backend = gst_mpp_rga_backend_new (&ops, &fake);
    fail_if (gst_mpp_rga_backend_supports_async (backend));
    gst_mpp_rga_backend_free (backend);
  }
  {
    /* After eight failures the tuple is demoted and skipped unsubmitted. */
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_FAILED};

    backend = gst_mpp_rga_backend_new (&fake_ops, &fake);
    for (guint i = 0; i < GST_MPP_RGA_DEMOTION_THRESHOLD; i++)
      fail_unless_equals_int (gst_mpp_rga_backend_process (backend,
              GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12,
              GST_VIDEO_FORMAT_NV12, &request), GST_MPP_RGA_BLIT_FAILED);
    fail_unless_equals_int (gst_mpp_rga_backend_process (backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12,
            GST_VIDEO_FORMAT_NV12, &request), GST_MPP_RGA_TUPLE_DEMOTED);
    fail_unless_equals_int (fake.process_calls, GST_MPP_RGA_DEMOTION_THRESHOLD);
    gst_mpp_rga_backend_free (backend);
  }
}
GST_END_TEST;

GST_START_TEST (test_fence_status_poll_results)
{
  const gshort refused[] = { POLLIN | POLLERR, POLLIN | POLLHUP,
    POLLIN | POLLNVAL, POLLOUT };
  gint idle = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  gint ready = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  gint queries;

  fail_unless (idle >= 0 && ready >= 0);
  /* An interrupted poll is retried; a stale EINTR after a quiet poll is
   * not an interruption. */
  fake_clock_start (G_USEC_PER_SEC, ready, 0);
  fake_clock_eintr = 1;
  fail_unless_equals_int (gst_mpp_rga_fence_status (ready, 0),
      GST_MPP_RGA_FENCE_COMPLETE);
  fail_unless_equals_int (fake_clock_polls, 2);
  fail_unless_equals_int (g_atomic_int_get (&fake_sync_last_fd), ready);
  fake_clock_start (G_USEC_PER_SEC, idle, 0);
  fake_clock_eintr = 1;
  fail_unless_equals_int (gst_mpp_rga_fence_status (idle, 0),
      GST_MPP_RGA_FENCE_PENDING);
  fail_unless_equals_int (fake_clock_polls, 2);
  /* Readable with an error condition, or not readable, is not complete,
   * and the fence is not even queried. */
  for (guint i = 0; i < G_N_ELEMENTS (refused); i++) {
    fake_clock_start (G_USEC_PER_SEC, ready, 0);
    fake_clock_revents = refused[i];
    queries = g_atomic_int_get (&fake_sync_queries);
    fail_unless_equals_int (gst_mpp_rga_fence_status (ready, 0),
        GST_MPP_RGA_FENCE_PENDING);
    fail_unless_equals_int (g_atomic_int_get (&fake_sync_queries), queries);
  }
  /* The caller's timeout reaches poll unchanged. */
  fake_clock_start (G_USEC_PER_SEC, idle, 0);
  fail_unless_equals_int (gst_mpp_rga_fence_status (idle, 7),
      GST_MPP_RGA_FENCE_PENDING);
  fail_unless_equals_int (fake_clock_polls, 1);
  fail_unless_equals_int (fake_clock_timeouts[0], 7);
  /* A missing or absent fence is answered without polling. */
  fake_clock_start (G_USEC_PER_SEC, GST_MPP_RGA_FENCE_MISSING, 0);
  fail_unless_equals_int (gst_mpp_rga_fence_status (GST_MPP_RGA_FENCE_MISSING,
          10), GST_MPP_RGA_FENCE_PENDING);
  fail_unless_equals_int (fake_clock_polls, 0);
  fake_clock_start (G_USEC_PER_SEC, -1, 0);
  fail_unless_equals_int (gst_mpp_rga_fence_status (-1, 10),
      GST_MPP_RGA_FENCE_COMPLETE);
  fail_unless_equals_int (fake_clock_polls, 0);
  fake_clock_stop ();
  close (idle);
  close (ready);
}
GST_END_TEST;

GST_START_TEST (test_cached_submission_wraps_handles_with_their_own_geometry)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 256);
  const GstMppRgaIm2dRequest *r = &fake.last_request;

  /* A crop and a padded output make every width, height and pitch differ;
   * check_submitted compares each wrapped field with the request. */
  g_object_set (test.convert, "crop-x", 16u, "crop-y", 8u, "crop-w", 288u,
      "crop-h", 224u, NULL);
  cache_transform (&test, input, output);
  fail_unless (r->src_handle != 0 && r->dst_handle != 0);
  fail_unless_equals_int (r->src_rect_width, 288);
  fail_unless_equals_int (r->src_width, 320);
  fail_unless_equals_int (r->dst_height, 240);
  fail_unless_equals_int (r->dst_hstride, 256);
  fail_unless_equals_int (submitted_src.width, 320);
  fail_unless_equals_int (submitted_src.height, 240);
  fail_unless_equals_int (submitted_dst.height, 240);
  fail_unless_equals_int (submitted_dst.hstride, 256);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_async_failure_drops_the_frame_and_goes_synchronous)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_FAILED};
  TestConvert test = test_convert_new (&fake);
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstHarness *h;

  gst_object_ref_sink (test.convert);
  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  g_object_set (test.convert, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, allocator, NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1");
  /* The refused asynchronous frame is never pushed, and the next frame is
   * converted synchronously. */
  fail_if (gst_harness_push (h, standard_buffer (GST_VIDEO_FORMAT_NV12, 64,
              48)) == GST_FLOW_OK);
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless_equals_int (gst_harness_push (h,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48)), GST_FLOW_OK);
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless_equals_int (fake.process_calls, 1);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  gst_harness_teardown (h);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_async_success_without_a_fence_posts_an_error)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .missing_fence = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstBus) bus = gst_bus_new ();
  GstBuffer *in = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GstBuffer *out = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GstMessage *message;
  GError *error = NULL;
  guint resource = 0;

  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48");
  fail_if (klass->transform (base, in, out) == GST_FLOW_OK);
  while ((message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR))) {
    gst_message_parse_error (message, &error, NULL);
    resource += g_error_matches (error, GST_RESOURCE_ERROR,
        GST_RESOURCE_ERROR_FAILED);
    g_clear_error (&error);
    gst_message_unref (message);
  }
  fail_unless_equals_int (resource, 1);
  /* The frame can never be proven complete: stop gives up on it after its
   * deadline, here on a clock that moves a second per read. */
  fake_clock_start (G_USEC_PER_SEC, -1, 0);
  fake_clock_tick = G_USEC_PER_SEC;
  fail_unless (klass->stop (base));
  fake_clock_stop ();
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_device_loss_retires_cached_imports)
{
  {
    /* Synchronous: the idle imports are released at once. */
    FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_FAILED,
      .process_errno = ENODEV };
    TestConvert test = cache_convert_new (&fake);
    GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);

    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test.convert)->transform
        (GST_BASE_TRANSFORM (test.convert), input, output), GST_FLOW_ERROR);
    fail_unless_equals_int (import_calls, 2);
    fail_unless_equals_int (outstanding_imports, 0);
    test_convert_clear (&test);
    gst_buffer_unref (input);
    gst_buffer_unref (output);
  }
  {
    /* Asynchronous: the leased imports are retired, so the same buffers are
     * imported afresh. */
    FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_FAILED,
      .process_errno = ENODEV };
    TestConvert test = cache_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    guint imports = import_calls;

    g_object_set (test.convert, "async-depth", 1, NULL);
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform
        (base, input, output), GST_FLOW_ERROR);
    fail_unless_equals_int (import_calls - imports, 2);
    fail_if (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, input,
            output) == GST_FLOW_OK);
    fail_unless_equals_int (import_calls - imports, 4);
    fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
    fail_unless_fences_closed (&fake);
    test_convert_clear (&test);
    fail_unless_equals_int (outstanding_imports, 0);
    gst_buffer_unref (input);
    gst_buffer_unref (output);
  }
  {
    /* Fit: a bar that loses the device releases the idle imports too. */
    FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS };
    TestConvert test = cache_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBuffer *input = new_nv12_buffer (TRUE, 128, 68, 128, 68);
    GstBuffer *output = new_nv12_buffer (TRUE, 96, 68, 96, 68);
    guint imports = import_calls;

    fit_allocator (&test);
    g_object_set (test.convert, "fit", TRUE, NULL);
    set_convert_caps (test.convert,
        "video/x-raw(memory:DMABuf),format=NV12,width=128,height=68",
        "video/x-raw(memory:DMABuf),format=NV12,width=96,height=68");
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform
        (base, input, output), GST_FLOW_OK);
    fail_unless_equals_int (import_calls - imports, 2);
    fail_unless_equals_int (outstanding_imports, 2);
    fake.fail_job = fake.job_count + 1;
    fake.process_errno = ENODEV;
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform
        (base, input, output), GST_FLOW_ERROR);
    fail_unless_equals_int (outstanding_imports, 0);
    test_convert_clear (&test);
    gst_buffer_unref (input);
    gst_buffer_unref (output);
  }
}
GST_END_TEST;

GST_START_TEST (test_debug_staging_copies_and_releases_every_staging_buffer)
{
  const gchar *nv12 = "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48";

  /* case 0: system input; 1: system output, both mappable staging.
   * case 2: system input; 3: system output, staging that cannot be mapped.
   * case 4: system input while flushing. */
  for (guint i = 0; i < 5; i++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    TestDmaAllocator *alloc = fit_allocator (&test);
    gboolean output_side = i == 1 || i == 3;
    GstBuffer *system = gst_buffer_new_allocate (NULL, 4608, NULL);
    GstBuffer *dma = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
    guint64 fallback = 0;
    GstFlowReturn expected = i < 2 ? GST_FLOW_OK : i < 4 ?
        GST_FLOW_NOT_NEGOTIATED : GST_FLOW_FLUSHING;

    alloc->unmappable = i == 2 || i == 3;
    g_setenv ("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
    set_convert_caps (test.convert, nv12, nv12);
    if (i == 4)
      GST_BASE_TRANSFORM_GET_CLASS (base)->sink_event (base,
          gst_event_new_flush_start ());
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform
        (base, output_side ? dma : system, output_side ? system : dma),
        expected);
    g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
    fail_unless_equals_int (fake.process_calls, i < 2 || i == 3);
    fail_unless_equals_int (alloc->allocations, 1);
    fail_unless_equals_int (alloc->frees, 1);
    g_object_get (test.convert, "conversion-fallback-frames", &fallback, NULL);
    fail_unless_equals_uint64 (fallback, i < 2);
    gst_buffer_unref (system);
    gst_buffer_unref (dma);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_output_meta_uses_the_visible_width_not_the_pitch)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBuffer *input = standard_buffer (GST_VIDEO_FORMAT_BGRA, 70, 48);
  GstBuffer *output = standard_buffer (GST_VIDEO_FORMAT_NV12, 70, 48);
  GstVideoMeta *meta;

  fail_unless (gst_buffer_remove_meta (output,
          (GstMeta *) gst_buffer_get_video_meta (output)));
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=BGRA,width=70,height=48",
      "video/x-raw(memory:DMABuf),format=NV12,width=70,height=48");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          input, output), GST_FLOW_OK);
  meta = gst_buffer_get_video_meta (output);
  fail_unless (meta != NULL);
  fail_unless_equals_int (meta->width, 70);
  fail_unless_equals_int (meta->height, 48);
  fail_unless_equals_int (meta->stride[0], 72);
  fail_unless_equals_int (fake.last_request.dst_wstride, 72);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_last_job_is_keyed_by_its_source_format)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBuffer *input = standard_buffer (GST_VIDEO_FORMAT_NV12, 128, 68);
  GstBuffer *output = standard_buffer (GST_VIDEO_FORMAT_BGRA, 96, 68);

  fit_allocator (&test);
  g_object_set (test.convert, "fit", TRUE, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=128,height=68",
      "video/x-raw(memory:DMABuf),format=BGRA,width=96,height=68");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          input, output), GST_FLOW_OK);
  fail_unless (fake.job_count >= 2);
  /* Bars are BGRA to BGRA; the picture is NV12 to BGRA. */
  fail_unless_equals_int (fake.keys[0].in_format, GST_VIDEO_FORMAT_BGRA);
  fail_unless_equals_int (fake.keys[fake.job_count - 1].in_format,
      GST_VIDEO_FORMAT_NV12);
  fail_unless_equals_int (fake.keys[fake.job_count - 1].out_format,
      GST_VIDEO_FORMAT_BGRA);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

typedef struct
{
  GstVideoFormat format;
  gint width, height, stride, rows;
} GeometryImage;

/* A buffer with the given pixel pitch and row count for any fit format. */
static GstBuffer *
geometry_image_buffer (const GeometryImage * s)
{
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, };
  gint strides[GST_VIDEO_MAX_PLANES] = { 0, };
  gint bpp = s->format == GST_VIDEO_FORMAT_BGRA ? 4 :
      s->format == GST_VIDEO_FORMAT_BGR ? 3 :
      s->format == GST_VIDEO_FORMAT_RGB16 ? 2 : 1;
  gsize plane = (gsize) s->stride * bpp * s->rows;

  strides[0] = strides[1] = s->stride * bpp;
  offsets[1] = plane;
  if (s->format == GST_VIDEO_FORMAT_NV12)
    return new_video_buffer (TRUE, s->format, s->width, s->height, 2, offsets,
        strides, plane * 3 / 2);
  if (s->format == GST_VIDEO_FORMAT_NV16)
    return new_video_buffer (TRUE, s->format, s->width, s->height, 2, offsets,
        strides, plane * 2);
  return new_video_buffer (TRUE, s->format, s->width, s->height, 1, offsets,
      strides, plane);
}

/* One fit conversion. crop is x, y, w, h; par is the input aspect ratio. */
static GstFlowReturn
geometry_fit_frame (TestConvert * test, const GeometryImage * in, const GeometryImage * out,
    const guint crop[4], gint par_n, gint par_d)
{
  GstBaseTransform *base = GST_BASE_TRANSFORM (test->convert);
  g_autofree gchar *in_caps = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=%s,width=%d,height=%d,pixel-aspect-ratio=%d/%d",
      gst_video_format_to_string (in->format), in->width, in->height,
      par_n ? par_n : 1, par_d ? par_d : 1);
  g_autofree gchar *out_caps = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=%s,width=%d,height=%d", gst_video_format_to_string (out->format),
      out->width, out->height);
  GstBuffer *input = geometry_image_buffer (in);
  GstBuffer *output = geometry_image_buffer (out);
  GstFlowReturn flow;

  g_object_set (test->convert, "fit", TRUE, "crop-x", crop[0], "crop-y",
      crop[1], "crop-w", crop[2], "crop-h", crop[3], NULL);
  set_convert_caps (test->convert, in_caps, out_caps);
  flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, input, output);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  return flow;
}

static gint
job_with_operation (const FakeRga * fake, GstMppRgaOperation operation)
{
  for (guint i = 0; i < fake->job_count; i++)
    if (fake->keys[i].operation == operation)
      return i;
  return -1;
}

GST_START_TEST (test_fit_geometry_boundaries)
{
  const guint none[4] = { 0, 0, 0, 0 };
  const GeometryImage nv12_128x68 = { GST_VIDEO_FORMAT_NV12, 128, 68, 128, 68 };
  const struct {
    GeometryImage in, out;
    guint crop[4];
    gint par_n, par_d;
    gboolean accepted;
  } cases[] = {
    /* RGB565 rows need 8-pixel alignment, BGR rows 16. */
    {{GST_VIDEO_FORMAT_RGB16, 136, 68, 136, 68}, nv12_128x68, {0}, 0, 0, TRUE},
    {{GST_VIDEO_FORMAT_BGR, 136, 68, 136, 68}, nv12_128x68, {0}, 0, 0, FALSE},
    /* Every crop value must be even on its own (RGB crops may be odd). */
    {{GST_VIDEO_FORMAT_BGRA, 136, 70, 136, 70},
        {GST_VIDEO_FORMAT_BGRA, 128, 68, 128, 68}, {1, 1, 134, 68}, 0, 0, FALSE},
    {{GST_VIDEO_FORMAT_BGRA, 136, 70, 136, 70},
        {GST_VIDEO_FORMAT_BGRA, 128, 68, 128, 68}, {0, 1, 133, 68}, 0, 0, FALSE},
    {{GST_VIDEO_FORMAT_BGRA, 136, 70, 136, 70},
        {GST_VIDEO_FORMAT_BGRA, 128, 68, 128, 68}, {0, 0, 133, 69}, 0, 0, FALSE},
    {{GST_VIDEO_FORMAT_BGRA, 136, 69, 136, 69},
        {GST_VIDEO_FORMAT_BGRA, 128, 68, 128, 68}, {0}, 0, 0, FALSE},
    {{GST_VIDEO_FORMAT_NV16, 136, 68, 144, 69}, nv12_128x68, {0}, 0, 0, FALSE},
    /* Pitches and row counts past 8176 are fine while the image is not. */
    {{GST_VIDEO_FORMAT_NV12, 1024, 68, 8192, 68},
        {GST_VIDEO_FORMAT_NV12, 1024, 68, 1024, 68}, {0}, 0, 0, TRUE},
    {{GST_VIDEO_FORMAT_NV12, 128, 68, 128, 8192}, nv12_128x68, {0}, 0, 0, TRUE},
    {{GST_VIDEO_FORMAT_NV12, 1024, 68, 1024, 68},
        {GST_VIDEO_FORMAT_NV12, 1024, 68, 8192, 68}, {0}, 0, 0, TRUE},
    {nv12_128x68, {GST_VIDEO_FORMAT_NV12, 128, 68, 128, 8192}, {0}, 0, 0, TRUE},
    /* More than 65535 output rows cannot be described to RGA. */
    {nv12_128x68, {GST_VIDEO_FORMAT_NV12, 96, 68, 96, 65538}, {0}, 0, 0, FALSE},
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    guint64 rejected = 0;

    fit_allocator (&test);
    fail_unless_equals_int (geometry_fit_frame (&test, &cases[i].in, &cases[i].out,
            cases[i].crop, cases[i].par_n, cases[i].par_d),
        cases[i].accepted ? GST_FLOW_OK : GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (fake.process_calls > 0, cases[i].accepted);
    g_object_get (test.convert, "layout-rejections", &rejected, NULL);
    fail_unless_equals_uint64 (rejected, !cases[i].accepted);
    test_convert_clear (&test);
  }

  {
    /* An ideal height of 66.8 is within two pixels of the 68-row canvas and
     * keeps it whole instead of rounding down to 66. */
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    const GeometryImage in = { GST_VIDEO_FORMAT_NV12, 272, 142, 272, 142 };

    fit_allocator (&test);
    fail_unless_equals_int (geometry_fit_frame (&test, &in, &nv12_128x68, none, 1, 1),
        GST_FLOW_OK);
    fail_unless_equals_int (fake.job_count, 1);
    fail_unless_equals_int (fake.last_request.dst_y, 0);
    fail_unless_equals_int (fake.last_request.dst_rect_width, 128);
    fail_unless_equals_int (fake.last_request.dst_rect_height, 68);
    test_convert_clear (&test);
  }
  {
    /* A picture rounded down to nothing is refused before any allocation. */
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    const GeometryImage in = { GST_VIDEO_FORMAT_NV12, 1024, 2, 1024, 2 };
    const GeometryImage out = { GST_VIDEO_FORMAT_NV12, 68, 68, 80, 68 };

    fail_unless_equals_int (geometry_fit_frame (&test, &in, &out, none, 1, 1),
        GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (alloc->allocations, 0);
    fail_unless_equals_int (fake.process_calls, 0);
    test_convert_clear (&test);
  }
  {
    /* The turned canvas is sized from the output's visible size, not its
     * pitch, row count or picture: 68 x 130 rounds up to 80 x 144. */
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    const GeometryImage in = { GST_VIDEO_FORMAT_NV12, 200, 136, 208, 136 };
    const GeometryImage out = { GST_VIDEO_FORMAT_NV12, 130, 68, 160, 96 };
    guint canvases = 0;

    fail_unless_equals_int (geometry_fit_frame (&test, &in, &out, none, 1, 1),
        GST_FLOW_OK);
    fail_unless (job_with_operation (&fake, GST_MPP_RGA_OP_ROTATE_CANVAS) >= 0);
    for (guint i = 0; i < MIN (alloc->allocations, 8); i++)
      if (alloc->allocated_size[i] != 80 * 16 * 3 / 2) {
        fail_unless_equals_uint64 (alloc->allocated_size[i], 80 * 144 * 3 / 2);
        canvases++;
      }
    fail_unless_equals_int (canvases, 1);
    test_convert_clear (&test);
  }
  for (guint tall = 0; tall < 2; tall++) {
    /* Non-square pixels need a reduction on one axis only: the other axis
     * keeps the cropped source size, not the uncropped one. */
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    const GeometryImage in = { GST_VIDEO_FORMAT_NV12, 1024, 1024, 1024, 1024 };
    const GeometryImage wide = { GST_VIDEO_FORMAT_NV12, 4096, 68, 4096, 68 };
    const GeometryImage narrow = { GST_VIDEO_FORMAT_NV12, 68, 4096, 80, 4096 };
    const guint crop_w[4] = { 0, 0, 1000, 0 };
    const guint crop_h[4] = { 0, 0, 0, 1000 };
    gint reduce;

    fit_allocator (&test);
    fail_unless_equals_int (geometry_fit_frame (&test, &in, tall ? &narrow : &wide,
            tall ? crop_h : crop_w, tall ? 1 : 16, tall ? 16 : 1), GST_FLOW_OK);
    reduce = job_with_operation (&fake, GST_MPP_RGA_OP_REDUCE);
    fail_unless (reduce >= 0);
    fail_unless_equals_int (fake.jobs[reduce].dst_rect_width, tall ? 128 : 1000);
    fail_unless_equals_int (fake.jobs[reduce].dst_rect_height, tall ? 1000 : 128);
    test_convert_clear (&test);
  }
  {
    /* A refused reduction surface refuses the frame before any job. */
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    const GeometryImage in = { GST_VIDEO_FORMAT_NV12, 1024, 1024, 1024, 1024 };
    const GeometryImage out = { GST_VIDEO_FORMAT_NV12, 4096, 68, 4096, 68 };
    const guint crop_w[4] = { 0, 0, 1000, 0 };

    alloc->refuse_size = 1008 * 128 * 3 / 2;
    fail_unless_equals_int (geometry_fit_frame (&test, &in, &out, crop_w, 16, 1),
        GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (fake.process_calls, 0);
    test_convert_clear (&test);
  }
  {
    /* BGRA black does not depend on the range: one tile serves both. */
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    TestDmaAllocator *alloc = fit_allocator (&test);
    const gchar *ranges[] = { "sRGB", "1:1:5:1" };

    expect_tile (alloc, 96, 10);
    g_object_set (test.convert, "fit", TRUE, NULL);
    for (guint i = 0; i < 2; i++) {
      g_autofree gchar *out_caps = g_strdup_printf ("video/x-raw(memory:DMABuf),"
          "format=BGRA,width=96,height=68,colorimetry=%s", ranges[i]);
      GstBuffer *input = standard_buffer (GST_VIDEO_FORMAT_NV12, 128, 68);
      GstBuffer *output = standard_buffer (GST_VIDEO_FORMAT_BGRA, 96, 68);

      set_convert_caps (test.convert,
          "video/x-raw(memory:DMABuf),format=NV12,width=128,height=68", out_caps);
      fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform
          (base, input, output), GST_FLOW_OK);
      gst_buffer_unref (input);
      gst_buffer_unref (output);
    }
    fail_unless_equals_int (alloc->tiles, 1);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_crop_of_a_tall_frame_below_its_width)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBuffer *input = standard_buffer (GST_VIDEO_FORMAT_NV12, 48, 96);
  GstBuffer *output = standard_buffer (GST_VIDEO_FORMAT_NV12, 48, 32);

  /* A crop origin below the frame width keeps the rest of the height. */
  g_object_set (test.convert, "crop-y", 64u, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=48,height=96",
      "video/x-raw(memory:DMABuf),format=NV12,width=48,height=32");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.last_request.src_y, 64);
  fail_unless_equals_int (fake.last_request.src_rect_height, 32);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_restart_and_flush_during_a_fit_plan_invalidate_the_frame)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  TestDmaAllocator *alloc = fit_allocator (&test);
  GstBuffer *input = standard_buffer (GST_VIDEO_FORMAT_NV12, 128, 68);
  GstBuffer *output = standard_buffer (GST_VIDEO_FORMAT_NV12, 96, 68);

  /* A stop, a start and a complete flush while the black tile is being
   * allocated: every one of them moves the generation, so the frame is
   * dropped as flushed and nothing is submitted. */
  g_object_set (test.convert, "fit", TRUE, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=128,height=68",
      "video/x-raw(memory:DMABuf),format=NV12,width=96,height=68");
  alloc->restart_on_alloc = base;
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base,
          input, output), GST_FLOW_FLUSHING);
  fail_unless_equals_int (fake.process_calls, 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_late_frame_dropped_by_qos_in_async_mode)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstHarness *h;
  GstBuffer *late, *timely;

  gst_object_ref_sink (test.convert);
  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  g_object_set (test.convert, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, allocator, NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1");
  fail_unless (gst_harness_push_upstream_event (h,
          gst_event_new_qos (GST_QOS_TYPE_UNDERFLOW, 1.0, 0, GST_SECOND)));
  /* A frame known to be late is skipped quietly, without a submission. */
  late = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GST_BUFFER_PTS (late) = 0;
  fail_unless_equals_int (gst_harness_push (h, late), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_async_calls, 0);
  timely = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GST_BUFFER_PTS (timely) = 2 * GST_SECOND;
  fail_unless_equals_int (gst_harness_push (h, timely), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  gst_harness_teardown (h);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_synchronous_frame_in_async_mode_pushes_its_output)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstBuffer *inputs[2];
  GstHarness *h;

  gst_object_ref_sink (test.convert);
  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  g_object_set (test.convert, "async-depth", 1, NULL);
  g_setenv ("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, allocator, NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1");
  /* System-memory input is staged, so it converts synchronously; its place
   * in the pipeline still carries the converted output, not the input. */
  for (guint i = 0; i < 2; i++) {
    inputs[i] = gst_buffer_new_allocate (NULL, 4608, NULL);
    fail_unless_equals_int (gst_harness_push (h, gst_buffer_ref (inputs[i])),
        GST_FLOW_OK);
  }
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
  fail_unless_equals_int (fake.process_calls, 2);
  fail_unless_equals_int (fake.process_async_calls, 0);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 2);
  for (guint i = 0; i < 2; i++) {
    GstBuffer *out = gst_harness_pull (h);

    fail_unless (out != inputs[0] && out != inputs[1]);
    fail_unless (gst_is_dmabuf_memory (gst_buffer_peek_memory (out, 0)));
    gst_buffer_unref (out);
  }
  gst_harness_teardown (h);
  gst_buffer_unref (inputs[0]);
  gst_buffer_unref (inputs[1]);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_turning_async_off_pushes_the_pending_frame_first)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstHarness *h;
  GstBuffer *out;

  gst_object_ref_sink (test.convert);
  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  g_object_set (test.convert, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, allocator, NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48,framerate=30/1");
  out = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GST_BUFFER_PTS (out) = 0;
  fail_unless_equals_int (gst_harness_push (h, out), GST_FLOW_OK);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
  /* Going synchronous delivers the pending frame before the next one. */
  g_object_set (test.convert, "async-depth", 0, NULL);
  out = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GST_BUFFER_PTS (out) = GST_SECOND;
  fail_unless_equals_int (gst_harness_push (h, out), GST_FLOW_OK);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 2);
  out = gst_harness_pull (h);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (out), 0);
  gst_buffer_unref (out);
  out = gst_harness_pull (h);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (out), GST_SECOND);
  gst_buffer_unref (out);
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless_equals_int (fake.process_calls, 1);
  gst_harness_teardown (h);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_stop_gives_a_stuck_fence_exactly_its_deadline)
{
  FakeRga fake = {.available = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBus) bus = gst_bus_new ();
  gint stuck = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  GstBuffer *out = NULL;

  fail_unless (stuck >= 0);
  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (test.convert, "async-depth", 1, NULL);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48), stuck, &out),
      GST_FLOW_OK);
  inject_flush_pair (base);
  /* Each check of the stuck fence moves the clock one second: stop checks
   * it five times, gives up at its five-second deadline, and reports. */
  fake_clock_start (G_USEC_PER_SEC, stuck, G_USEC_PER_SEC);
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  fake_clock_stop ();
  fail_unless_equals_int (fake_clock_polls, 5);
  for (guint i = 0; i < 5; i++)
    fail_unless_equals_int (fake_clock_timeouts[i], 0);
  fail_unless (error_messages (bus) >= 1);
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_stop_waits_for_a_running_submission_until_its_deadline)
{
  FakeRga fake = { .available = TRUE };
  TestConvert test = cache_convert_new (&fake);
  CacheSubmit held = { .test = &test };
  GstMppRgaBackendOps ops = fake_ops;
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstBus) bus = gst_bus_new ();
  GstMessage *message;
  GError *error = NULL;
  guint resource = 0, imports;
  GThread *thread;

  ops.probe = cache_probe;
  ops.process = held_cache_process;
  gst_mpp_rga_backend_free (test.backend);
  test.backend = gst_mpp_rga_backend_new (&ops, &held);
  gst_rga_convert_set_backend_for_test (test.convert, test.backend);
  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_mutex_init (&held.lock);
  g_cond_init (&held.cond);
  held.input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  held.output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  thread = g_thread_new ("held-stop-submit", cache_submit_thread, &held);
  g_mutex_lock (&held.lock);
  while (!held.entered)
    g_cond_wait (&held.cond, &held.lock);
  g_mutex_unlock (&held.lock);
  imports = import_calls;
  /* A synchronous submission is still inside the backend: stop waits for it
   * until its deadline (here on a clock that moves a second per read), then
   * gives up, says so, and returns TRUE. */
  fake_clock_start (G_USEC_PER_SEC, -1, 0);
  fake_clock_tick = G_USEC_PER_SEC;
  fail_unless (klass->stop (base));
  fake_clock_stop ();
  while ((message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR))) {
    gst_message_parse_error (message, &error, NULL);
    resource += g_error_matches (error, GST_RESOURCE_ERROR,
        GST_RESOURCE_ERROR_FAILED);
    g_clear_error (&error);
    gst_message_unref (message);
  }
  fail_unless_equals_int (resource, 1);
  g_mutex_lock (&held.lock);
  held.resume = TRUE;
  g_cond_broadcast (&held.cond);
  g_mutex_unlock (&held.lock);
  g_thread_join (thread);
  /* The imports it used were retired by the stop: after a restart the same
   * buffers are imported afresh. */
  fail_unless (klass->start (base));
  cache_transform (&test, held.input, held.output);
  fail_unless_equals_int (import_calls - imports, 2);
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  gst_buffer_unref (held.input);
  gst_buffer_unref (held.output);
  g_mutex_clear (&held.lock);
  g_cond_clear (&held.cond);
}
GST_END_TEST;

GST_START_TEST (test_stopped_element_refuses_frames_until_started)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *in = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
  GstBuffer *out = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48",
      "video/x-raw(memory:DMABuf),format=NV12,width=64,height=48");
  fail_unless (klass->stop (base));
  fail_unless_equals_int (klass->transform (base, in, out), GST_FLOW_FLUSHING);
  fail_unless_equals_int (fake.process_calls, 0);
  fail_unless (klass->start (base));
  fail_unless_equals_int (klass->transform (base, in, out), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  gst_buffer_unref (in);
  gst_buffer_unref (out);
  test_convert_clear (&test);
}
GST_END_TEST;

typedef struct
{
  GMutex lock;
  GCond cond;
  gint destroyed;
} DestroyWatch;

static void
watch_destroyed (gpointer data, GstMiniObject * object)
{
  DestroyWatch *watch = data;

  (void) object;
  g_mutex_lock (&watch->lock);
  watch->destroyed++;
  g_cond_broadcast (&watch->cond);
  g_mutex_unlock (&watch->lock);
}

/* Waits, at most five seconds, until count buffers were destroyed. */
static gboolean
wait_destroyed (DestroyWatch * watch, gint count)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  gboolean done;

  g_mutex_lock (&watch->lock);
  while (watch->destroyed < count &&
      g_cond_wait_until (&watch->cond, &watch->lock, deadline));
  done = watch->destroyed >= count;
  g_mutex_unlock (&watch->lock);
  return done;
}

static guint
reaper_threads (void)
{
  GDir *dir = g_dir_open ("/proc/self/task", 0, NULL);
  const gchar *name;
  guint count = 0;

  fail_unless (dir != NULL);
  while ((name = g_dir_read_name (dir))) {
    g_autofree gchar *path = g_build_filename ("/proc/self/task", name, "comm",
        NULL);
    g_autofree gchar *comm = NULL;

    if (g_file_get_contents (path, &comm, NULL, NULL) &&
        g_str_has_prefix (comm, "rga-quarantine"))
      count++;
  }
  g_dir_close (dir);
  return count;
}

GST_START_TEST (test_reaper_serves_every_escape_with_one_thread)
{
  DestroyWatch watch = { 0, };

  g_mutex_init (&watch.lock);
  g_cond_init (&watch.cond);
  /* Two elements in turn give up on a stuck frame at stop. Each frame is
   * released by the one process-wide reaper once its fence completes, the
   * second one after the reaper had gone idle. */
  for (guint round = 0; round < 2; round++) {
    FakeRga fake = {.available = TRUE};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    gint stuck = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
    GstBuffer *frame = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
    GstBuffer *out = NULL;
    guint64 signal = 1;

    fail_unless (stuck >= 0);
    gst_mini_object_weak_ref (GST_MINI_OBJECT (frame), watch_destroyed, &watch);
    g_object_set (test.convert, "async-depth", 1, NULL);
    fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
            frame, stuck, &out), GST_FLOW_OK);
    inject_flush_pair (base);
    fake_clock_start (G_USEC_PER_SEC, stuck, G_USEC_PER_SEC);
    fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
    fake_clock_stop ();
    test_convert_clear (&test);
    fail_unless_equals_int (g_atomic_int_get (&watch.destroyed), round);
    fail_unless_equals_int (write (stuck, &signal, sizeof signal),
        sizeof signal);
    fail_unless (wait_destroyed (&watch, round + 1));
  }
  fail_unless_equals_int (reaper_threads (), 1);
  g_mutex_clear (&watch.lock);
  g_cond_clear (&watch.cond);
}
GST_END_TEST;

GST_START_TEST (test_failed_reaper_start_is_retried_by_the_next_escape)
{
  DestroyWatch watch = { 0, };
  gint fences[2];
  guint64 signal = 1;

  g_mutex_init (&watch.lock);
  g_cond_init (&watch.cond);
  /* The first escape cannot start a thread (no process slots); its frames
   * wait in the hand-off queue and the second escape starts the reaper,
   * which then releases both. */
  for (guint round = 0; round < 2; round++) {
    FakeRga fake = {.available = TRUE};
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBuffer *frame = standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48);
    GstBuffer *out = NULL;
    struct rlimit original, limited;

    fences[round] = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
    fail_unless (fences[round] >= 0);
    gst_mini_object_weak_ref (GST_MINI_OBJECT (frame), watch_destroyed, &watch);
    g_object_set (test.convert, "async-depth", 1, NULL);
    fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
            frame, fences[round], &out), GST_FLOW_OK);
    inject_flush_pair (base);
    fail_unless_equals_int (getrlimit (RLIMIT_NPROC, &original), 0);
    limited = original;
    limited.rlim_cur = 0;
    if (round == 0)
      fail_unless_equals_int (setrlimit (RLIMIT_NPROC, &limited), 0);
    fake_clock_start (G_USEC_PER_SEC, fences[round], G_USEC_PER_SEC);
    fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
    fake_clock_stop ();
    fail_unless_equals_int (setrlimit (RLIMIT_NPROC, &original), 0);
    test_convert_clear (&test);
  }
  fail_unless_equals_int (g_atomic_int_get (&watch.destroyed), 0);
  for (guint i = 0; i < 2; i++)
    fail_unless_equals_int (write (fences[i], &signal, sizeof signal),
        sizeof signal);
  fail_unless (wait_destroyed (&watch, 2));
  g_mutex_clear (&watch.lock);
  g_cond_clear (&watch.cond);
}
GST_END_TEST;

GST_START_TEST (test_frame_before_negotiation_is_refused_in_async_mode)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);

  /* The base class refuses a frame before caps; the refusal reaches the
   * caller unchanged. */
  g_object_set (test.convert, "async-depth", 1, NULL);
  fail_unless (gst_pad_set_active (GST_BASE_TRANSFORM_SRC_PAD (base), TRUE));
  fail_unless_equals_int (klass->submit_input_buffer (base, FALSE,
          standard_buffer (GST_VIDEO_FORMAT_NV12, 64, 48)),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fake.process_async_calls, 0);
  fail_unless (gst_pad_set_active (GST_BASE_TRANSFORM_SRC_PAD (base), FALSE));
  test_convert_clear (&test);
}
GST_END_TEST;

#if GST_CHECK_VERSION(1, 24, 0)
/* Negotiate one frame through a harness whose peer offers these caps, and
 * return the caps that reached it. */
static GstStructure *
negotiated_output (FakeRga * fake, GstVideoFormat format, const gchar * input,
    const gchar * offered)
{
  TestConvert test = test_convert_new (fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  g_autoptr (GstCaps) caps = NULL;
  GstStructure *output;
  GstHarness *h;

  gst_object_ref_sink (test.convert);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
  gst_harness_set_caps_str (h, input, offered);
  fail_unless_equals_int (gst_harness_push (h,
          standard_buffer (format, 640, 480)), GST_FLOW_OK);
  gst_buffer_unref (gst_harness_pull (h));
  caps = gst_pad_get_current_caps (h->sinkpad);
  output = gst_structure_copy (gst_caps_get_structure (caps, 0));
  gst_harness_teardown (h);
  test_convert_clear (&test);
  return output;
}

GST_START_TEST (test_drm_output_keeps_the_input_format)
{
  /* The peer takes more than one fourcc. A frame it can take as it is must
   * not be converted, whatever the order of the list. */
  const struct
  {
    GstVideoFormat format;
    const gchar *input, *offered, *drm_format;
  } cases[] = {
    {GST_VIDEO_FORMAT_NV12, "format=NV12", "{NV16,NV12}", "NV12"},
    {GST_VIDEO_FORMAT_NV12, "format=DMA_DRM,drm-format=NV12", "{NV16,NV12}",
        "NV12"},
    {GST_VIDEO_FORMAT_NV16, "format=NV16", "{NV12,NV16}", "NV16"},
    {GST_VIDEO_FORMAT_I420, "format=I420", "{NV12,YU12}", "YU12"},
    {GST_VIDEO_FORMAT_BGRA, "format=BGRA", "{NV12,AR24}", "AR24"},
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    g_autofree gchar *input = g_strdup_printf ("video/x-raw(memory:DMABuf),%s,"
        "width=640,height=480,framerate=30/1", cases[i].input);
    g_autofree gchar *offered = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=DMA_DRM,drm-format=%s,width=640,height=480,framerate=30/1",
        cases[i].offered);
    GstStructure *output = negotiated_output (&fake, cases[i].format, input,
        offered);

    fail_unless_equals_string (gst_structure_get_string (output, "drm-format"),
        cases[i].drm_format);
    fail_unless_equals_int (fake.process_calls, 1);
    fail_unless_equals_int (fake.last_request.src_format,
        expected_rga_format (cases[i].format));
    fail_unless_equals_int (fake.last_request.dst_format,
        expected_rga_format (cases[i].format));
    gst_structure_free (output);
  }
}
GST_END_TEST;
#endif

#if GST_CHECK_VERSION(1, 24, 0)
static void
check_pooled_nv12 (GstBuffer * buffer)
{
  GstVideoMeta *meta = gst_buffer_get_video_meta (buffer);

  fail_unless (meta != NULL);
  fail_unless_equals_int (meta->format, GST_VIDEO_FORMAT_NV12);
  fail_unless_equals_int (meta->n_planes, 2);
  fail_unless_equals_int (meta->stride[0], 1088);
  fail_unless_equals_int (meta->stride[1], 1088);
  fail_unless_equals_uint64 (meta->offset[1], 1088 * 1920);
}

GST_START_TEST (test_drm_caps_keep_the_plane_layout_of_pooled_buffers)
{
  /* The element upstream and the base class both configure our pools with the
   * negotiated caps. A 1080-pixel frame has a 1088-pixel pitch, which only the
   * buffer can tell. */
  const gchar *drm = "video/x-raw(memory:DMABuf),format=DMA_DRM,"
      "drm-format=NV12,width=1080,height=1920,framerate=30/1";

  for (guint fit = 0; fit < 2; fit++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    g_autoptr (GstCaps) caps = caps_from_string (drm);
    g_autoptr (GstQuery) query = gst_query_new_allocation (caps, TRUE);
    GstBuffer *in = NULL, *out;
    GstBufferPool *pool = NULL;
    GstStructure *config;
    guint size, min, max;
    GstHarness *h;

    gst_object_ref_sink (test.convert);
    g_object_set (test.convert, "fit", (gboolean) fit, NULL);
    h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
    gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
    gst_harness_set_caps_str (h, drm, drm);

    fail_unless (gst_pad_peer_query (h->srcpad, query));
    fail_unless (gst_query_get_n_allocation_pools (query) > 0);
    gst_query_parse_nth_allocation_pool (query, 0, &pool, &size, &min, &max);
    config = gst_buffer_pool_get_config (pool);
    gst_buffer_pool_config_set_params (config, caps, size, min, max);
    fail_unless (gst_buffer_pool_set_config (pool, config));
    fail_unless (gst_buffer_pool_set_active (pool, TRUE));
    fail_unless_equals_int (gst_buffer_pool_acquire_buffer (pool, &in, NULL),
        GST_FLOW_OK);
    check_pooled_nv12 (in);

    fail_unless_equals_int (gst_harness_push (h, in), GST_FLOW_OK);
    out = gst_harness_pull (h);
    check_pooled_nv12 (out);
    fail_unless_equals_int (fake.process_calls, 1);
    fail_unless_equals_int (fake.last_request.src_wstride, 1088);
    fail_unless_equals_int (fake.last_request.dst_wstride, 1088);
    fail_unless_equals_int (fake.last_request.dst_width, 1080);
    gst_buffer_unref (out);
    gst_harness_teardown (h);
    fail_unless (gst_buffer_pool_set_active (pool, FALSE));
    gst_object_unref (pool);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_drm_output_keeps_the_input_colorimetry)
{
  /* BT.709 at a size whose default matrix is BT.601. A YUV output says which
   * matrix its pixels use; an RGB output does not take a YUV matrix, and a
   * matrix the peer asks for stays. */
  const struct
  {
    GstVideoFormat format;
    const gchar *input, *offered, *colorimetry;
    gboolean fallback;
  } cases[] = {
    {GST_VIDEO_FORMAT_NV12, "format=NV12,colorimetry=bt709",
        "drm-format=NV12", "bt709", FALSE},
    {GST_VIDEO_FORMAT_NV12, "format=DMA_DRM,drm-format=NV12,colorimetry=bt709",
        "drm-format=NV16", "bt709", FALSE},
    {GST_VIDEO_FORMAT_BGRA, "format=BGRA,colorimetry=sRGB",
        "drm-format=AR24", "sRGB", FALSE},
    {GST_VIDEO_FORMAT_NV12, "format=NV12,colorimetry=bt709",
        "drm-format=AR24", NULL, FALSE},
    {GST_VIDEO_FORMAT_NV12, "format=NV12,colorimetry=bt709",
        "drm-format=NV12,colorimetry=bt601", "bt601", TRUE},
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    g_autofree gchar *input = g_strdup_printf ("video/x-raw(memory:DMABuf),%s,"
        "width=640,height=480,framerate=30/1", cases[i].input);
    g_autofree gchar *offered = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=DMA_DRM,%s,width=640,height=480,framerate=30/1",
        cases[i].offered);
    GstStructure *output = negotiated_output (&fake, cases[i].format, input,
        offered);

    fail_unless_equals_string (gst_structure_get_string (output, "colorimetry"),
        cases[i].colorimetry);
    /* Unchanged colours are not a conversion the hardware cannot express. */
    fail_unless_equals_int (fake.last_request.csc_fallback, cases[i].fallback);
    gst_structure_free (output);
  }
}
GST_END_TEST;
#endif

GST_START_TEST (test_layout_beyond_the_integer_range_is_refused)
{
  /* Plane geometry whose vertical pitch or byte count only fits a small
   * buffer once it wraps. None of it describes the memory that arrived. */
  const struct
  {
    GstVideoFormat format;
    guint n_planes;
    gsize offsets[3];
    gint strides[3];
  } cases[] = {
    {GST_VIDEO_FORMAT_NV12, 2, {0, -G_GUINT64_CONSTANT (64) * 44739242},
        {64, 64}},
    {GST_VIDEO_FORMAT_I420, 3, {0, -G_GUINT64_CONSTANT (64) * 89478484,
            -G_GUINT64_CONSTANT (2863311424)}, {64, 32, 32}},
    {GST_VIDEO_FORMAT_BGRA, 1, {0}, {1 << 28}},
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    g_autofree gchar *input = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=%s,width=64,height=48,framerate=30/1",
        gst_video_format_to_string (cases[i].format));
    guint64 rejected = 0;
    GstHarness *h;

    gst_object_ref_sink (test.convert);
    h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
    gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
    gst_harness_set_caps_str (h, input, "video/x-raw(memory:DMABuf),"
        "format=NV12,width=64,height=48,framerate=30/1");
    fail_unless_equals_int (gst_harness_push (h, new_video_buffer (TRUE,
                cases[i].format, 64, 48, cases[i].n_planes, cases[i].offsets,
                cases[i].strides, 12288)), GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (fake.process_calls, 0);
    g_object_get (test.convert, "layout-rejections", &rejected, NULL);
    fail_unless_equals_uint64 (rejected, 1);
    gst_harness_teardown (h);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_refused_frame_keeps_the_waiting_one_with_fit_off)
{
  /* Frame 0 waits when an input that does not match the negotiated layout is
   * refused, twice in a row. Frame 0 must still come out, ahead of the next
   * good frame. */
  const gsize offsets[][GST_VIDEO_MAX_PLANES] = {
    {0, 336 * 320}, {0, -G_GUINT64_CONSTANT (320)}
  };
  const gint strides[][GST_VIDEO_MAX_PLANES] = { {336, 336}, {320, 320} };
  const guint widths[] = { 336, 320 };

  for (guint i = 0; i < G_N_ELEMENTS (widths); i++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    GstHarness *h = refusal_harness (&test, fit_allocator (&test), FALSE);
    const guint order[] = { 0, 2 };

    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
    for (guint k = 0; k < 2; k++)
      fail_unless_equals_int (gst_harness_push (h, new_video_buffer (TRUE,
                  GST_VIDEO_FORMAT_NV12, widths[i], 320, 2, offsets[i],
                  strides[i], 336 * 320 * 3 / 2)), GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

static Suite *
rgaconvert_suite (void)
{
  Suite *suite = suite_create ("rgaconvert");
  TCase *test_case = tcase_create ("element");
  tcase_add_test (test_case, test_interpolation_and_seven_argument_fallback);
  tcase_add_test (test_case, test_cache_reuses_handles_and_dispose_releases_every_import);
  tcase_add_test (test_case, test_cache_new_fd_and_recycled_fd_import_current_bytes);
  tcase_add_test (test_case, test_cache_lru_bound_and_import_failure_fd_fallback);
  tcase_add_test (test_case, test_cache_default_off_and_stop_restart_reimport);
  tcase_add_test (test_case, test_cache_real_pool_recycles_without_reimport);
  tcase_add_test (test_case, test_cache_size_and_layout_changes_invalidate_import);
  tcase_add_test (test_case, test_cache_eviction_during_concurrent_submission_keeps_lease);
  tcase_add_test (test_case, test_cache_quarantined_imports_survive_eviction_and_caps_change);
  tcase_add_test (test_case, test_mpp_blit_uses_im2d_and_explicit_rollback);

  tcase_set_timeout (test_case, 15);
  tcase_add_checked_fixture (test_case, clear_cpu_copy_env,
      clear_cpu_copy_env);
  tcase_add_test (test_case, test_caps_and_property_contract);
  tcase_add_test (test_case, test_fit_rectangles_and_pixel_aspect_changes);
  tcase_add_test (test_case, test_fit_full_frame_matches_default_request);
  tcase_add_test (test_case, test_fit_caps_both_directions);
  tcase_add_test (test_case, test_fit_colorimetry_identity);
  tcase_add_test (test_case, test_fit_refuses_invalid_geometry);
  tcase_add_test (test_case, test_fit_even_side_bars_at_rga_minimum);
  tcase_add_test (test_case, test_fit_repaints_black_and_replaces_tile_on_color_change);
  tcase_add_test (test_case,
      test_fit_paints_bars_when_the_output_states_no_range);
  tcase_add_test (test_case, test_fit_plans_every_job_without_a_stated_range);
  tcase_add_test (test_case, test_fit_reduction_boundary_and_rotated_scale);
  tcase_add_test (test_case, test_fit_reduce_only_picture_fence);
  tcase_add_test (test_case, test_fit_direct_request_lists);
  tcase_add_test (test_case, test_fit_copies_every_bar_without_scaling);
  tcase_add_test (test_case, test_fit_rotated_canvas_requests_and_sizes);
  tcase_add_test (test_case, test_fit_anamorphic_mixed_scale);
  tcase_add_test (test_case, test_fit_rotated_reduction_minimum_pitch);
  tcase_add_test (test_case, test_fit_reduction_crops_once_and_converts_on_the_rgb_leg);
  tcase_add_test (test_case, test_fit_thin_sides_and_intermediate_survive_quarantine);
  tcase_add_test (test_case, test_fit_flush_between_jobs);
  tcase_add_test (test_case, test_fit_flush_at_last_bar_and_picture);
  tcase_add_test (test_case, test_fit_flush_while_planning_or_before_async);
  tcase_add_test (test_case, test_fit_unavailable_scratch_and_debug_staging);
  tcase_add_test (test_case, test_fit_missing_dma_allocator);
  tcase_add_test (test_case, test_fit_zero_is_a_valid_dma_fd);
  tcase_add_test (test_case, test_fit_reuses_only_matching_imports_and_counts_csc_once);
  tcase_add_test (test_case, test_fit_picture_demotion_despite_successful_bars);
  tcase_add_test (test_case, test_fit_fault_charges_only_submitted_operation);
  tcase_add_test (test_case, test_fit_off_preserves_ready_frame_on_async_error);
  tcase_add_test (test_case, test_fit_output_pool_refusal);
  tcase_add_test (test_case, test_fit_output_pool_refusal_on_first_frame);
  tcase_add_test (test_case, test_fit_output_pool_refusal_during_flush);
  tcase_add_test (test_case, test_fit_output_pool_refusal_twice);
  tcase_add_test (test_case, test_fit_output_pool_refusal_then_eos);
  tcase_add_test (test_case, test_fit_failure_stops_publication_and_isolates_picture);
  tcase_add_test (test_case, test_fit_bgra_pitch_before_any_bar);
  tcase_add_test (test_case, test_fit_input_stride_and_crop_limits);
  tcase_add_test (test_case, test_fit_visible_size_endpoints);
  tcase_add_test (test_case, test_fit_checks_scale_minimum_alignment_and_enlargement);
  tcase_add_test (test_case, test_fit_im2d_wraps_output_fd_and_pitch);
  tcase_add_test (test_case, test_backend_status_result_and_operation_maps);
  tcase_add_test (test_case, test_backend_colorimetry_modes_and_fallback_count);
  tcase_add_test (test_case, test_backend_configure_im2d_order_and_errors);
  tcase_add_test (test_case, test_backend_submit_modes_and_status);
  tcase_add_test (test_case, test_backend_resolves_improcess_opt_from_the_runtime);
  tcase_add_test (test_case, test_backend_real_probe_and_default_backend);
  tcase_add_test (test_case, test_backend_process_result_classes);
  tcase_add_test (test_case,
      test_layout_matrix_accepts_linear_images_and_rejects_each_rule);
  tcase_add_test (test_case, test_output_meta_added_from_negotiated_layout);
  tcase_add_test (test_case, test_crop_and_output_geometry_rules);
  tcase_add_test (test_case, test_properties_round_trip_and_side_effects);
  tcase_add_test (test_case, test_latency_query_adds_one_frame_at_depth_one);
  tcase_add_test (test_case,
      test_fence_wait_lasts_the_timeout_then_disables_async);
  tcase_add_test (test_case, test_flush_inside_a_fence_wait_returns_flushing);
  tcase_add_test (test_case, test_start_refused_while_a_fence_wait_is_active);
  tcase_add_test (test_case, test_flushing_refuses_submission_and_output);
  tcase_add_test (test_case,
      test_quarantine_reaped_by_submit_generate_and_release);
  tcase_add_test (test_case, test_qos_drop_and_depth_zero_in_async_mode);
  tcase_add_test (test_case,
      test_async_depth_with_debug_staging_keeps_frame_order);
  tcase_add_test (test_case, test_debug_staging_copies_input_and_output);
  tcase_add_test (test_case, test_fit_fence_descriptor_zero_is_closed);
  tcase_add_test (test_case, test_cache_import_failure_parameters_and_release);
  tcase_add_test (test_case, test_metas_follow_the_frame_except_layout_and_crop);
  tcase_add_test (test_case,
      test_decide_allocation_prefers_dmabuf_pools_and_params);
  tcase_add_test (test_case,
      test_decide_allocation_applies_the_padding_a_peer_offers);
  tcase_add_test (test_case, test_propose_allocation_offers_aligned_pool_and_meta);
  tcase_add_test (test_case,
      test_transform_caps_per_input_identity_and_preference);
  tcase_add_test (test_case, test_fixate_caps_crop_rotation_and_colorimetry);
  tcase_add_test (test_case, test_set_caps_and_unit_size_rules);
  tcase_add_test (test_case, test_caps_change_releases_cached_imports);
  tcase_add_test (test_case,
      test_transform_before_caps_refuses_and_releases_the_lock);
  tcase_add_test (test_case, test_frames_need_one_importable_dmabuf_each);
  tcase_add_test (test_case, test_usage_flags_for_each_turn_and_flip);
  tcase_add_test (test_case,
      test_fence_wait_polls_every_10_ms_until_exactly_the_timeout);
  tcase_add_test (test_case, test_flush_during_a_fence_wait_ends_the_wait_at_once);
  tcase_add_test (test_case,
      test_quarantine_report_after_exactly_two_seconds_once_per_start);
  tcase_add_test (test_case,
      test_frame_flushed_before_its_submission_returns_keeps_its_fence);
  tcase_add_test (test_case, test_cache_busy_import_is_not_reused_after_invalidation);
  tcase_add_test (test_case, test_cache_full_of_leases_falls_back_to_descriptors);
  tcase_add_test (test_case,
      test_cache_imports_a_private_duplicate_even_at_descriptor_zero);
  tcase_add_test (test_case, test_cache_duplicate_failure_falls_back_to_descriptors);
  tcase_add_test (test_case, test_cache_survives_a_restart);
  tcase_add_test (test_case, test_debug_staging_without_an_allocator_refuses);
  tcase_add_test (test_case, test_negotiation_debug_log_formats_live_caps);
  tcase_add_test (test_case, test_property_values_are_kept_apart);
  tcase_add_test (test_case, test_backend_probe_accepts_descriptor_zero);
  tcase_add_test (test_case,
      test_async_failure_drops_the_frame_and_goes_synchronous);
  tcase_add_test (test_case, test_async_success_without_a_fence_posts_an_error);
  tcase_add_test (test_case, test_device_loss_retires_cached_imports);
  tcase_add_test (test_case,
      test_debug_staging_copies_and_releases_every_staging_buffer);
  tcase_add_test (test_case,
      test_output_meta_uses_the_visible_width_not_the_pitch);
  tcase_add_test (test_case, test_fit_last_job_is_keyed_by_its_source_format);
  tcase_add_test (test_case, test_fit_geometry_boundaries);
  tcase_add_test (test_case, test_crop_of_a_tall_frame_below_its_width);
  tcase_add_test (test_case,
      test_restart_and_flush_during_a_fit_plan_invalidate_the_frame);
  tcase_add_test (test_case, test_late_frame_dropped_by_qos_in_async_mode);
  tcase_add_test (test_case,
      test_synchronous_frame_in_async_mode_pushes_its_output);
  tcase_add_test (test_case,
      test_turning_async_off_pushes_the_pending_frame_first);
  tcase_add_test (test_case, test_stop_gives_a_stuck_fence_exactly_its_deadline);
  tcase_add_test (test_case,
      test_stop_waits_for_a_running_submission_until_its_deadline);
  tcase_add_test (test_case, test_stopped_element_refuses_frames_until_started);
  tcase_add_test (test_case, test_reaper_serves_every_escape_with_one_thread);
  tcase_add_test (test_case,
      test_failed_reaper_start_is_retried_by_the_next_escape);
  tcase_add_test (test_case,
      test_frame_before_negotiation_is_refused_in_async_mode);
#if GST_CHECK_VERSION(1, 24, 0)
  tcase_add_test (test_case, test_drm_output_keeps_the_input_format);
  tcase_add_test (test_case, test_drm_output_keeps_the_input_colorimetry);
  tcase_add_test (test_case,
      test_drm_caps_keep_the_plane_layout_of_pooled_buffers);
#endif
  tcase_add_test (test_case, test_layout_beyond_the_integer_range_is_refused);
  tcase_add_test (test_case,
      test_refused_frame_keeps_the_waiting_one_with_fit_off);
  tcase_add_test (test_case,
      test_latency_query_scales_depth_and_honours_direction);
  tcase_add_test (test_case, test_pause_keeps_the_pending_frame_for_eos);
  tcase_add_test (test_case, test_backend_refuses_missing_arguments);
  tcase_add_test (test_case,
      test_backend_async_results_capability_and_demotion);
  tcase_add_test (test_case, test_fence_status_poll_results);
  tcase_add_test (test_case,
      test_cached_submission_wraps_handles_with_their_own_geometry);
  tcase_add_test (test_case, test_fit_failed_bar_keeps_borrowed_tile);
  tcase_add_test (test_case, test_fit_descriptor_ledger_on_success_error_and_flush);
  tcase_add_test (test_case, test_fit_async_im2d_submission_matches_the_request);
  tcase_add_test (test_case, test_fit_output_pool_refusal_closes_every_descriptor);
  tcase_add_test (test_case,
      test_rotation_and_crop_fixate_natural_output_dimensions);
  tcase_add_test (test_case, test_caps_negotiation_matrix);
  tcase_add_test (test_case, test_fixation_preserves_omitted_yuv_colorimetry);
  tcase_add_test (test_case,
      test_transform_caps_prefers_identity_colorimetry_both_directions);
  tcase_add_test (test_case, test_fixation_does_not_relabel_explicit_bt709_or_rgb);
  tcase_add_test (test_case, test_colorimetry_reaches_improcess);
  tcase_add_test (test_case, test_unspecified_colorimetry_uses_video_info_defaults);
  tcase_add_test (test_case, test_stride_only_does_not_request_csc);
  tcase_add_test (test_case, test_color_space_changes_and_unsupported_modes);
  tcase_add_test (test_case,
      test_one_process_call_honors_stride_crop_and_transform);
  tcase_add_test (test_case, test_system_memory_input_is_typed_refusal);
  tcase_add_test (test_case,
      test_invalid_stride_layout_updates_rejection_counters);
  tcase_add_test (test_case, test_backend_failure_updates_drop_counter);
  tcase_add_test (test_case,
      test_unavailable_backend_fails_ready_with_typed_error);
  tcase_add_test (test_case,
      test_allocation_offers_and_accepts_dmabuf_pool);
  tcase_add_test (test_case,
      test_allocation_query_pool_references_are_released);
  tcase_add_test (test_case,
      test_async_depth_property_contract_and_default_is_synchronous);
  tcase_add_test (test_case,
      test_async_depth_one_submits_async_only_when_the_runtime_can);
  tcase_add_test (test_case,
      test_async_submit_is_never_reached_without_a_dmabuf_pair);
  tcase_add_test (test_case,
      test_depth_one_holds_a_frame_and_eos_drains_it_in_order);
  tcase_add_test (test_case, test_unsignalled_fence_timeout_keeps_descriptor_owned);
  tcase_add_test (test_case, test_timeout_never_returns_unfinished_output);
  tcase_add_test (test_case,
      test_flush_start_quarantines_input_and_output_without_waiting);
  tcase_add_test (test_case,
      test_stop_retains_never_signalled_frame_past_error_deadline);
  tcase_add_test (test_case, test_stop_escape_reaps_after_element_finalization);
  tcase_add_test (test_case, test_stop_escape_keeps_inflight_submit_alive);
  tcase_add_test (test_case,
      test_old_but_completed_frame_does_not_report_stop_timeout);
  tcase_add_test (test_case,
      test_real_transform_chain_orders_buffers_events_and_caps);
  tcase_add_test (test_case,
      test_a_synchronous_frame_never_overtakes_a_pipelined_one);
  tcase_add_test (test_case,
      test_flush_stop_discards_the_held_frame_and_never_pushes_it);
  tcase_add_test (test_case, test_backend_async_capability_and_fence_ownership);
  tcase_add_test (test_case,
      test_readable_error_fence_is_not_successful_completion);
  tcase_add_test (test_case,
      test_readable_fence_requires_verified_terminal_status);
  tcase_add_test (test_case,
      test_error_fence_drops_output_and_releases_terminal_frame);
  tcase_add_loop_test (test_case,
      test_error_fence_reclaims_quarantine_without_early_release, 0, 2);
  suite_add_tcase (suite, test_case);
  return suite;
}

GST_CHECK_MAIN (rgaconvert);
