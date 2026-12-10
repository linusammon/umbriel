#include "render/egl.h"
#include "render/fx_renderer/fx_renderer.h"

#include <EGL/egl.h>
#include <drm_fourcc.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/interface.h>
#include <wlr/util/log.h>

static void handle_buffer_destroy(struct wlr_addon* addon) {
  struct fx_framebuffer* buffer = wl_container_of(addon, buffer, addon);
  fx_framebuffer_destroy(buffer);
}

static const struct wlr_addon_interface buffer_addon_impl = {
    .name = "fx_framebuffer",
    .destroy = handle_buffer_destroy,
};

#ifndef GL_PACK_ROW_LENGTH
#define GL_PACK_ROW_LENGTH 0x0D02
#endif

// A framebuffer's only backing in readback mode is a GL texture, so scratch framebuffers get a wlr_buffer that holds no
// memory and just carries the size and format.
struct fx_scratch_buffer {
  struct wlr_buffer base;
  uint32_t format;
};

static void scratch_buffer_destroy(struct wlr_buffer* wlr_buffer) {
  struct fx_scratch_buffer* scratch = wl_container_of(wlr_buffer, scratch, base);
  wlr_buffer_finish(wlr_buffer);
  free(scratch);
}

static const struct wlr_buffer_impl scratch_buffer_impl = {
    .destroy = scratch_buffer_destroy,
};

static bool is_scratch_buffer(const struct wlr_buffer* wlr_buffer) { return wlr_buffer->impl == &scratch_buffer_impl; }

bool fx_buffer_is_scratch(const struct wlr_buffer* buffer) { return is_scratch_buffer(buffer); }

static uint32_t scratch_buffer_format(struct wlr_buffer* wlr_buffer) {
  struct fx_scratch_buffer* scratch = wl_container_of(wlr_buffer, scratch, base);
  return scratch->format;
}

static struct wlr_buffer* scratch_buffer_create(int width, int height, uint32_t format) {
  struct fx_scratch_buffer* scratch = calloc(1, sizeof(*scratch));
  if (scratch == NULL) {
    return NULL;
  }
  wlr_buffer_init(&scratch->base, &scratch_buffer_impl, width, height);
  scratch->format = format;
  return &scratch->base;
}

static bool readback_supported_format(uint32_t drm_format) {
  switch (drm_format) {
  case DRM_FORMAT_ARGB8888:
  case DRM_FORMAT_XRGB8888:
  case DRM_FORMAT_ABGR8888:
  case DRM_FORMAT_XBGR8888:
    return true;
  default:
    return false;
  }
}

// A readback that only copies drawn regions leaves everything else as the buffer's earlier frames wrote it. Copy a
// whole frame now and then so that a draw that escaped the tracking cannot leave stale pixels on screen for long.
#define READBACK_FULL_INTERVAL 240

// Reading a frame back is mostly a memcpy out of the driver's staging memory, and a single thread is bound by that.
// Large reads are split into bands that helper threads read in parallel, each through its own GL context that shares
// the output texture. UMBRIEL_READBACK_THREADS overrides the thread count, 1 disables it.
#define READBACK_MAX_THREADS 8
#define READBACK_PARALLEL_MIN_PIXELS (256 * 256)

struct band_job {
  GLuint texture;
  GLenum format;
  int x, y, w, h;
  char* dst;
  size_t stride;
};

static struct {
  pthread_mutex_t lock;
  pthread_cond_t wake, done;
  unsigned generation;
  int pending, started, failed;
  int threads;
  bool initialized;
  EGLDisplay display;
  EGLContext share;
  struct band_job jobs[READBACK_MAX_THREADS];
} band_pool = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

static void band_read(GLuint fbo, const struct band_job* job, bool attach) {
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  if (attach) {
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, job->texture, 0);
  }
  glPixelStorei(GL_PACK_ALIGNMENT, 4);
  glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(job->stride / 4));
  glReadPixels(
      job->x, job->y, job->w, job->h, job->format, GL_UNSIGNED_BYTE,
      job->dst + (size_t)job->y * job->stride + (size_t)job->x * 4
  );
  glPixelStorei(GL_PACK_ROW_LENGTH, 0);
  if (attach) {
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
  }
}

static void* band_worker(void* arg) {
  const int index = (int)(intptr_t)arg;
  // Shared contexts must agree with the renderer's context on these attributes.
  const EGLint attribs[] = {
      EGL_CONTEXT_CLIENT_VERSION,
      2,
      EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT,
      EGL_LOSE_CONTEXT_ON_RESET_EXT,
      EGL_CONTEXT_RELEASE_BEHAVIOR_KHR,
      EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR,
      EGL_NONE,
  };
  eglBindAPI(EGL_OPENGL_ES_API);
  EGLContext context = eglCreateContext(band_pool.display, EGL_NO_CONFIG_KHR, band_pool.share, attribs);
  bool ok = context != EGL_NO_CONTEXT
      && eglMakeCurrent(band_pool.display, EGL_NO_SURFACE, EGL_NO_SURFACE, context) == EGL_TRUE;
  GLuint fbo = 0;
  if (ok) {
    glGenFramebuffers(1, &fbo);
  }
  pthread_mutex_lock(&band_pool.lock);
  band_pool.started++;
  band_pool.failed += ok ? 0 : 1;
  pthread_cond_signal(&band_pool.done);
  pthread_mutex_unlock(&band_pool.lock);
  if (!ok) {
    return NULL;
  }

  unsigned seen = 0;
  for (;;) {
    pthread_mutex_lock(&band_pool.lock);
    while (band_pool.generation == seen) {
      pthread_cond_wait(&band_pool.wake, &band_pool.lock);
    }
    seen = band_pool.generation;
    const struct band_job job = band_pool.jobs[index];
    pthread_mutex_unlock(&band_pool.lock);

    band_read(fbo, &job, true);
    // The caller reads the memory as soon as every band is done.
    glFinish();

    pthread_mutex_lock(&band_pool.lock);
    if (--band_pool.pending == 0) {
      pthread_cond_signal(&band_pool.done);
    }
    pthread_mutex_unlock(&band_pool.lock);
  }
  return NULL;
}

static int band_pool_threads(void) {
  if (band_pool.initialized) {
    return band_pool.threads;
  }
  band_pool.initialized = true;
  band_pool.threads = 1;

  long cpus = sysconf(_SC_NPROCESSORS_ONLN);
  int threads = cpus >= 8 ? 4 : cpus >= 4 ? 2 : 1;
  const char* env = getenv("UMBRIEL_READBACK_THREADS");
  if (env != NULL) {
    threads = atoi(env);
  }
  if (threads > READBACK_MAX_THREADS) {
    threads = READBACK_MAX_THREADS;
  }
  if (threads <= 1) {
    return 1;
  }

  band_pool.display = eglGetCurrentDisplay();
  band_pool.share = eglGetCurrentContext();
  if (band_pool.display == EGL_NO_DISPLAY || band_pool.share == EGL_NO_CONTEXT) {
    return 1;
  }
  int spawned = 0;
  for (int i = 0; i < threads - 1; i++) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, band_worker, (void*)(intptr_t)i) != 0) {
      break;
    }
    pthread_detach(thread);
    spawned++;
  }
  pthread_mutex_lock(&band_pool.lock);
  while (band_pool.started < spawned) {
    pthread_cond_wait(&band_pool.done, &band_pool.lock);
  }
  const bool usable = spawned == threads - 1 && band_pool.failed == 0;
  pthread_mutex_unlock(&band_pool.lock);
  if (!usable) {
    // A worker that has a context but no job slot would wait forever, so give up on all of them.
    wlr_log(WLR_INFO, "Parallel readback is unavailable, reading back on one thread");
    return 1;
  }
  band_pool.threads = threads;
  wlr_log(WLR_INFO, "Reading back with %d threads", threads);
  return threads;
}

static void read_bands(
    GLuint fbo, GLuint texture, GLenum format, const pixman_box32_t* box, char* dst, size_t stride, int threads
) {
  const int height = box->y2 - box->y1;
  pthread_mutex_lock(&band_pool.lock);
  for (int t = 0; t < threads; t++) {
    band_pool.jobs[t] = (struct band_job){
        .texture = texture,
        .format = format,
        .x = box->x1,
        .y = box->y1 + height * t / threads,
        .w = box->x2 - box->x1,
        .h = height * (t + 1) / threads - height * t / threads,
        .dst = dst,
        .stride = stride,
    };
  }
  band_pool.pending = threads - 1;
  band_pool.generation++;
  pthread_cond_broadcast(&band_pool.wake);
  pthread_mutex_unlock(&band_pool.lock);

  // The helpers read from the texture in other contexts, so the drawing has to be finished first.
  band_read(fbo, &band_pool.jobs[threads - 1], false);
  glFinish();

  pthread_mutex_lock(&band_pool.lock);
  while (band_pool.pending > 0) {
    pthread_cond_wait(&band_pool.done, &band_pool.lock);
  }
  pthread_mutex_unlock(&band_pool.lock);
}

// Temporary diagnostics, on by default, disable with UMBRIEL_READBACK_STATS=0: how long each readback waits for the GPU
// and how long the copy takes.
#define READBACK_STATS_FRAMES 60

static int stats_compare(const void* a, const void* b) {
  const double x = *(const double*)a, y = *(const double*)b;
  return (x > y) - (x < y);
}

static double stats_ms(const struct timespec* from, const struct timespec* to) {
  return (double)(to->tv_sec - from->tv_sec) * 1e3 + (double)(to->tv_nsec - from->tv_nsec) / 1e6;
}

static void stats_add(double gpu_ms, double copy_ms, double fraction, bool full, int width, int height) {
  static double gpu[READBACK_STATS_FRAMES], copy[READBACK_STATS_FRAMES];
  static double covered;
  static int count, fulls;
  static struct timespec window_start;
  if (count == 0) {
    clock_gettime(CLOCK_MONOTONIC, &window_start);
  }
  gpu[count] = gpu_ms;
  copy[count] = copy_ms;
  covered += fraction;
  fulls += full ? 1 : 0;
  if (++count < READBACK_STATS_FRAMES) {
    return;
  }
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  double gpu_sum = 0, copy_sum = 0;
  for (int i = 0; i < count; i++) {
    gpu_sum += gpu[i];
    copy_sum += copy[i];
  }
  qsort(gpu, (size_t)count, sizeof(double), stats_compare);
  qsort(copy, (size_t)count, sizeof(double), stats_compare);
  const double seconds = stats_ms(&window_start, &now) / 1e3;
  wlr_log(
      WLR_INFO,
      "readback %dx%d: %d frames in %.1fs (%.0f/s), %.0f%% of the frame copied, %d full | GPU wait avg %.1f p95 %.1f "
      "max "
      "%.1f ms | copy avg %.1f p95 %.1f max %.1f ms",
      width, height, count, seconds, count / seconds, 100.0 * covered / count, fulls, gpu_sum / count,
      gpu[(int)(count * 0.95)], gpu[count - 1], copy_sum / count, copy[(int)(count * 0.95)], copy[count - 1]
  );
  count = 0;
  covered = 0;
  fulls = 0;
}

bool fx_framebuffer_readback(struct fx_framebuffer* buffer, const pixman_region32_t* drawn) {
  if (is_scratch_buffer(buffer->buffer)) {
    return true;
  }

  const int width = buffer->buffer->width;
  const int height = buffer->buffer->height;
  const bool full = !buffer->readback_valid || drawn == NULL || ++buffer->readback_frames >= READBACK_FULL_INTERVAL;
  pixman_box32_t box = {0, 0, width, height};
  if (!full) {
    if (!pixman_region32_not_empty(drawn)) {
      // Nothing was drawn, so the memory already matches the texture.
      return true;
    }
    box = *pixman_region32_extents(drawn);
    box.x1 = box.x1 < 0 ? 0 : box.x1;
    box.y1 = box.y1 < 0 ? 0 : box.y1;
    box.x2 = box.x2 > width ? width : box.x2;
    box.y2 = box.y2 > height ? height : box.y2;
    if (box.x2 <= box.x1 || box.y2 <= box.y1) {
      return true;
    }
  }

  void* data;
  uint32_t format;
  size_t stride;
  if (!wlr_buffer_begin_data_ptr_access(buffer->buffer, WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &format, &stride)) {
    wlr_log(WLR_ERROR, "Cannot map the output buffer for readback");
    return false;
  }

  const GLuint fbo = fx_framebuffer_get_fbo(buffer);
  bool ok = fbo != 0 && stride % 4 == 0;
  if (ok) {
    // DRM ARGB8888 and XRGB8888 are BGRA bytes in memory.
    const GLenum read_format = format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_XBGR8888 ? GL_RGBA : GL_BGRA_EXT;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    static int stats = -1;
    if (stats < 0) {
      const char* env = getenv("UMBRIEL_READBACK_STATS");
      stats = env == NULL || strcmp(env, "0") != 0;
    }
    struct timespec t0, t1, t2;
    if (stats) {
      clock_gettime(CLOCK_MONOTONIC, &t0);
      glFinish();
      clock_gettime(CLOCK_MONOTONIC, &t1);
    }
    const int threads = band_pool_threads();
    const long pixels = (long)(box.x2 - box.x1) * (box.y2 - box.y1);
    if (threads > 1 && pixels >= READBACK_PARALLEL_MIN_PIXELS && box.y2 - box.y1 >= threads) {
      // The drawing must be finished before other contexts read it. glReadPixels would wait for it anyway.
      glFinish();
      read_bands(fbo, buffer->tex, read_format, &box, data, stride, threads);
    } else {
      glPixelStorei(GL_PACK_ALIGNMENT, 4);
      glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(stride / 4));
      glReadPixels(
          box.x1, box.y1, box.x2 - box.x1, box.y2 - box.y1, read_format, GL_UNSIGNED_BYTE,
          (char*)data + (size_t)box.y1 * stride + (size_t)box.x1 * 4
      );
      glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    }
    ok = glGetError() == GL_NO_ERROR;
    if (stats && ok) {
      clock_gettime(CLOCK_MONOTONIC, &t2);
      stats_add(
          stats_ms(&t0, &t1), stats_ms(&t1, &t2),
          (double)(box.x2 - box.x1) * (box.y2 - box.y1) / ((double)width * height), full, width, height
      );
    }
    if (ok && full) {
      buffer->readback_valid = true;
      buffer->readback_frames = 0;
    }
  }
  wlr_buffer_end_data_ptr_access(buffer->buffer);
  if (!ok) {
    wlr_log(WLR_ERROR, "Reading back the output buffer failed");
    buffer->readback_valid = false;
  }
  return ok;
}

static bool framebuffer_uses_texture(const struct fx_framebuffer* buffer) {
  if (buffer->renderer->readback) {
    return true;
  }
  // Opaque 10-bit EGLImages expose RGB10 textures, which GLES cannot attach
  // as color targets. Their renderbuffer views remain renderable.
  return buffer->owned && buffer->drm_format != DRM_FORMAT_XRGB2101010 && buffer->drm_format != DRM_FORMAT_XBGR2101010;
}

GLuint fx_framebuffer_get_texture(struct fx_framebuffer* buffer) {
  struct fx_renderer* renderer = buffer->renderer;
  if (renderer->readback) {
    return buffer->tex;
  }
  if (!renderer->procs.glEGLImageTargetTexture2DOES) {
    return 0;
  }

  const bool initial = buffer->tex == 0;
  if (initial) {
    glGenTextures(1, &buffer->tex);
    if (buffer->tex == 0) {
      return 0;
    }
  }
  // Renderbuffer-backed views need reimporting to observe producer updates.
  // External textures observe updates on binding.
  if (initial || (!buffer->external_only && !framebuffer_uses_texture(buffer))) {
    const GLenum target = buffer->external_only ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D;
    glBindTexture(target, buffer->tex);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (initial && buffer->owned) {
      glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    renderer->procs.glEGLImageTargetTexture2DOES(target, buffer->image);
    glBindTexture(target, 0);
  }
  return buffer->tex;
}

GLuint fx_framebuffer_get_fbo(struct fx_framebuffer* buffer) {
  if (buffer->external_only) {
    wlr_log(WLR_ERROR, "DMA-BUF format is external-only");
    return 0;
  }

  if (buffer->fbo) {
    return buffer->fbo;
  }

  push_fx_debug(buffer->renderer);

  const bool texture_attachment = framebuffer_uses_texture(buffer);
  if (texture_attachment) {
    // Use one GL object for rendering and sampling so the driver tracks their
    // ordering without aliasing separate EGLImage renderbuffer/texture siblings.
    GLint previous_texture;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    const GLuint texture = fx_framebuffer_get_texture(buffer);
    glBindTexture(GL_TEXTURE_2D, previous_texture);
    if (texture == 0) {
      pop_fx_debug(buffer->renderer);
      return 0;
    }
  } else if (!buffer->rbo) {
    glGenRenderbuffers(1, &buffer->rbo);
    glBindRenderbuffer(GL_RENDERBUFFER, buffer->rbo);
    buffer->renderer->procs.glEGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER, buffer->image);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
  }

  glGenFramebuffers(1, &buffer->fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, buffer->fbo);
  if (texture_attachment) {
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffer->tex, 0);
  } else {
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, buffer->rbo);
  }
  GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);

  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
    wlr_log(WLR_ERROR, "Failed to create FBO");
    glDeleteFramebuffers(1, &buffer->fbo);
    buffer->fbo = 0;
  }

  pop_fx_debug(buffer->renderer);

  return buffer->fbo;
}

bool fx_framebuffer_ensure_stencil(struct fx_framebuffer* buffer) {
  if (buffer->sb) {
    return true;
  }
  GLuint fbo = fx_framebuffer_get_fbo(buffer);
  if (!fbo) {
    return false;
  }

  push_fx_debug(buffer->renderer);

  glGenRenderbuffers(1, &buffer->sb);
  glBindRenderbuffer(GL_RENDERBUFFER, buffer->sb);
  glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, buffer->buffer->width, buffer->buffer->height);
  glBindRenderbuffer(GL_RENDERBUFFER, 0);

  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, buffer->sb);
  GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
    wlr_log(WLR_ERROR, "Failed to attach stencil buffer to FBO");
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    glDeleteRenderbuffers(1, &buffer->sb);
    buffer->sb = 0;
  }

  pop_fx_debug(buffer->renderer);

  return buffer->sb != 0;
}

uint64_t fx_framebuffer_bytes(const struct fx_framebuffer* fb) {
  if (fb == NULL || fb->buffer == NULL) {
    return 0;
  }
  uint64_t bpp = fb->drm_format == DRM_FORMAT_ABGR16161616F ? 8 : 4;
  return (uint64_t)fb->buffer->width * (uint64_t)fb->buffer->height * bpp;
}

void fx_framebuffer_get_or_create_custom(
    struct fx_renderer* renderer, struct wlr_allocator* allocator, int width, int height, uint32_t format,
    struct fx_framebuffer** fx_framebuffer, bool* failed
) {
  if (*failed) {
    return;
  }

  if (*fx_framebuffer != NULL) {
    struct wlr_buffer* wlr_buffer = (*fx_framebuffer)->buffer;
    if (wlr_buffer != NULL) {
      if (wlr_buffer->width == width && wlr_buffer->height == height && (*fx_framebuffer)->drm_format == format) {
        return;
      }
      // Create a new wlr_buffer if it's null or if the output size has
      // changed
      wlr_buffer_drop(wlr_buffer);
    } else {
      fx_framebuffer_destroy(*fx_framebuffer);
    }
    *fx_framebuffer = NULL;
  }

  struct wlr_buffer* wlr_buffer = NULL;
  if (renderer->readback) {
    if (!readback_supported_format(format)) {
      wlr_log(WLR_ERROR, "Format 0x%08X cannot be used without dmabuf support", format);
      *failed = true;
      return;
    }
    wlr_buffer = scratch_buffer_create(width, height, format);
  } else {
    // Get the best supported DRM format (DMABUF if supported)
    const struct wlr_drm_format_set* texture_formats =
        wlr_renderer_get_texture_formats(&renderer->wlr_renderer, renderer->wlr_renderer.render_buffer_caps);
    const struct wlr_drm_format_set* formats =
        format == DRM_FORMAT_ABGR16161616F ? wlr_egl_get_dmabuf_render_formats(renderer->egl) : texture_formats;
    const struct wlr_drm_format* drm_format = wlr_drm_format_set_get(formats, format);
    if (drm_format == NULL) {
      wlr_log(WLR_ERROR, "Failed to get a supported format while allocating buffer");
      *failed = true;
      return;
    }

    wlr_buffer = wlr_allocator_create_buffer(allocator, width, height, drm_format);
  }
  if (wlr_buffer == NULL) {
    wlr_log(WLR_ERROR, "Failed to allocate wlr_buffer");
    *failed = true;
    return;
  }

  *fx_framebuffer = fx_framebuffer_get_or_create(renderer, wlr_buffer);
  if (*fx_framebuffer == NULL) {
    wlr_log(WLR_ERROR, "Failed to allocate fx_buffer");
    wlr_buffer_drop(wlr_buffer);
    *failed = true;
    return;
  }
  (*fx_framebuffer)->owned = true;
  GLuint fbo = fx_framebuffer_get_fbo(*fx_framebuffer);
  if (fbo == 0) {
    wlr_buffer_drop(wlr_buffer);
    *fx_framebuffer = NULL;
    *failed = true;
    return;
  }

  renderer->stats.alloc_count++;

  // Allocated DMA-BUF contents are undefined. This is especially visible
  // with FP16 effect buffers, where a blur kernel can spread extreme values
  // far beyond the region that has been rendered so far.
  GLboolean scissor_enabled = glIsEnabled(GL_SCISSOR_TEST);
  GLfloat clear_color[4];
  glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glDisable(GL_SCISSOR_TEST);
  glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
  glClear(GL_COLOR_BUFFER_BIT);
  glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
  if (scissor_enabled) {
    glEnable(GL_SCISSOR_TEST);
  }
}

bool (*fx_buffer_dmabuf_hook)(struct wlr_buffer* buffer, struct wlr_dmabuf_attributes* attribs) = NULL;

bool fx_buffer_get_dmabuf(struct wlr_buffer* buffer, struct wlr_dmabuf_attributes* attribs) {
  if (fx_buffer_dmabuf_hook != NULL && fx_buffer_dmabuf_hook(buffer, attribs)) {
    return true;
  }
  return wlr_buffer_get_dmabuf(buffer, attribs);
}

struct fx_framebuffer* fx_framebuffer_get_or_create(struct fx_renderer* renderer, struct wlr_buffer* wlr_buffer) {
  struct wlr_addon* addon = wlr_addon_find(&wlr_buffer->addons, renderer, &buffer_addon_impl);
  if (addon) {
    struct fx_framebuffer* buffer = wl_container_of(addon, buffer, addon);
    return buffer;
  }

  struct fx_framebuffer* buffer = calloc(1, sizeof(*buffer));
  if (buffer == NULL) {
    wlr_log_errno(WLR_ERROR, "Allocation failed");
    return NULL;
  }
  buffer->buffer = wlr_buffer;
  buffer->renderer = renderer;

  struct wlr_dmabuf_attributes dmabuf = {0};
  if (renderer->readback) {
    uint32_t drm_format = DRM_FORMAT_INVALID;
    if (is_scratch_buffer(wlr_buffer)) {
      drm_format = scratch_buffer_format(wlr_buffer);
    } else {
      struct wlr_shm_attributes shm;
      if (wlr_buffer_get_shm(wlr_buffer, &shm)) {
        drm_format = shm.format;
      }
    }
    if (!readback_supported_format(drm_format)) {
      wlr_log(WLR_ERROR, "Format 0x%08X cannot be used without dmabuf support", drm_format);
      goto error_buffer;
    }
    buffer->drm_format = drm_format;
    buffer->image = EGL_NO_IMAGE_KHR;
    buffer->external_only = false;

    glGenTextures(1, &buffer->tex);
    if (buffer->tex == 0) {
      goto error_buffer;
    }
    glBindTexture(GL_TEXTURE_2D, buffer->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    // Store ARGB8888 and XRGB8888 as BGRA, the order memory wants, so reading the frame back is a plain copy instead of
    // a per-pixel swizzle. Fall back to RGBA where the driver refuses.
    GLenum storage_format = GL_RGBA;
    if (drm_format == DRM_FORMAT_ARGB8888 || drm_format == DRM_FORMAT_XRGB8888) {
      while (glGetError() != GL_NO_ERROR) {
      }
      glTexImage2D(
          GL_TEXTURE_2D, 0, GL_BGRA_EXT, wlr_buffer->width, wlr_buffer->height, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, NULL
      );
      if (glGetError() == GL_NO_ERROR) {
        storage_format = GL_BGRA_EXT;
      }
    }
    if (storage_format == GL_RGBA) {
      glTexImage2D(
          GL_TEXTURE_2D, 0, GL_RGBA, wlr_buffer->width, wlr_buffer->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL
      );
    }
    glBindTexture(GL_TEXTURE_2D, 0);
  } else {
    if (!fx_buffer_get_dmabuf(wlr_buffer, &dmabuf)) {
      goto error_buffer;
    }
    buffer->drm_format = dmabuf.format;

    buffer->image = wlr_egl_create_image_from_dmabuf(renderer->egl, &dmabuf, &buffer->external_only);
    if (buffer->image == EGL_NO_IMAGE_KHR) {
      goto error_buffer;
    }
  }

  wlr_addon_init(&buffer->addon, &wlr_buffer->addons, renderer, &buffer_addon_impl);

  wl_list_insert(&renderer->buffers, &buffer->link);

  wlr_log(WLR_DEBUG, "Created GL FBO for buffer %dx%d", wlr_buffer->width, wlr_buffer->height);

  return buffer;

error_buffer:
  free(buffer);
  return NULL;
}

void fx_framebuffer_bind(struct fx_framebuffer* fx_buffer) {
  glBindFramebuffer(GL_FRAMEBUFFER, fx_framebuffer_get_fbo(fx_buffer));
}

void fx_framebuffer_release_effect_capture(struct fx_framebuffer* fx_buffer) {
  struct fx_framebuffer* capture = fx_buffer->effect_capture_buffer;
  fx_buffer->effect_capture_valid = false;
  fx_buffer->effect_capture_owner = NULL;
  if (capture == NULL) {
    return;
  }
  fx_buffer->effect_capture_buffer = NULL;
  capture->effect_capture_parent = NULL;
  wlr_buffer_drop(capture->buffer);
}

void fx_framebuffer_destroy(struct fx_framebuffer* fx_buffer) {
  if (!fx_buffer) {
    wlr_log(WLR_ERROR, "Trying to destroy an already destroyed fx_framebuffer");
    return;
  }

  if (fx_buffer->blend_buffer != NULL) {
    struct wlr_buffer* blend_buffer = fx_buffer->blend_buffer->buffer;
    fx_buffer->blend_buffer->blend_parent = NULL;
    fx_buffer->blend_buffer = NULL;
    wlr_buffer_drop(blend_buffer);
  }
  if (fx_buffer->blend_parent != NULL) {
    fx_buffer->blend_parent->blend_buffer = NULL;
    fx_buffer->blend_parent = NULL;
  }
  if (fx_buffer->sdr_capture_buffer != NULL) {
    struct wlr_buffer* capture_buffer = fx_buffer->sdr_capture_buffer->buffer;
    fx_buffer->sdr_capture_buffer->sdr_capture_parent = NULL;
    fx_buffer->sdr_capture_buffer = NULL;
    wlr_buffer_drop(capture_buffer);
  }
  if (fx_buffer->sdr_capture_parent != NULL) {
    fx_buffer->sdr_capture_parent->sdr_capture_buffer = NULL;
    fx_buffer->sdr_capture_parent->sdr_capture_valid = false;
    fx_buffer->sdr_capture_parent = NULL;
  }
  fx_framebuffer_release_effect_capture(fx_buffer);
  if (fx_buffer->effect_capture_parent != NULL) {
    fx_buffer->effect_capture_parent->effect_capture_buffer = NULL;
    fx_buffer->effect_capture_parent->effect_capture_valid = false;
    fx_buffer->effect_capture_parent = NULL;
  }

  // Release the framebuffer
  wl_list_remove(&fx_buffer->link);
  wlr_addon_finish(&fx_buffer->addon);

  struct wlr_egl_context prev_ctx;
  if (wlr_egl_make_current(fx_buffer->renderer->egl, &prev_ctx)) {
    glDeleteFramebuffers(1, &fx_buffer->fbo);
    glDeleteRenderbuffers(1, &fx_buffer->rbo);
    glDeleteTextures(1, &fx_buffer->tex);
    glDeleteRenderbuffers(1, &fx_buffer->sb);
    wlr_egl_restore_context(&prev_ctx);
  }

  if (fx_buffer->image != EGL_NO_IMAGE_KHR) {
    wlr_egl_destroy_image(fx_buffer->renderer->egl, fx_buffer->image);
  }
  free(fx_buffer);
}
