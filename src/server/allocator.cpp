#include "server/allocator.h"

#include "server/allocator_policy.h"
#include "wlr.h"

#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>

extern "C" {
#include <umbrielfx/render/fx_renderer/fx_renderer.h>
#include <umbrielfx/render/pixel_format.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/dmabuf.h>
}

namespace umbriel {
  namespace {

    struct AlignedUdmabufAllocator {
      wlr_allocator base;
      int fd;
      // Report buffers as shm-only to everything except the renderer, see fx_buffer_dmabuf_hook.
      bool hideDmabuf;
      // fd is a vgem node instead of /dev/udmabuf. Kernels without CONFIG_UDMABUF, such as WSL2's, usually still
      // ship vgem, whose dumb buffers export as mmap-able dmabufs.
      bool vgem;
    };

    // Allocates the memory behind one buffer as a dmabuf that is also valid as a shm pool.
    struct SharedMemory {
      int dmabufFd = -1;
      int shmFd = -1;
      int stride = 0;
    };

    bool createUdmabufMemory(int udmabufFd, size_t size, int stride, SharedMemory& out) {
      int memfd = memfd_create("wlroots-aligned", MFD_CLOEXEC | MFD_ALLOW_SEALING);
      if (memfd < 0) {
        wlr_log_errno(WLR_ERROR, "memfd_create() failed");
        return false;
      }

      if (ftruncate(memfd, static_cast<off_t>(size)) < 0) {
        wlr_log_errno(WLR_ERROR, "ftruncate() failed");
        close(memfd);
        return false;
      }

      if (fcntl(memfd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK) < 0) {
        wlr_log_errno(WLR_ERROR, "fcntl(F_ADD_SEALS) failed");
        close(memfd);
        return false;
      }

      struct udmabuf_create udmabuf_create = {};
      udmabuf_create.memfd = static_cast<__u32>(memfd);
      udmabuf_create.flags = UDMABUF_FLAGS_CLOEXEC;
      udmabuf_create.offset = 0;
      udmabuf_create.size = size;

      int dmabuf_fd = ioctl(udmabufFd, UDMABUF_CREATE, &udmabuf_create);
      if (dmabuf_fd < 0) {
        wlr_log_errno(WLR_ERROR, "ioctl(UDMABUF_CREATE) failed");
        close(memfd);
        return false;
      }

      out.dmabufFd = dmabuf_fd;
      out.shmFd = memfd;
      out.stride = stride;
      return true;
    }

    bool createVgemMemory(int vgemFd, int stride, int allocHeight, SharedMemory& out) {
      drm_mode_create_dumb create = {};
      create.width = static_cast<__u32>(stride / 4);
      create.height = static_cast<__u32>(allocHeight);
      create.bpp = 32;
      if (drmIoctl(vgemFd, DRM_IOCTL_MODE_CREATE_DUMB, &create) < 0) {
        wlr_log_errno(WLR_ERROR, "vgem dumb buffer creation failed");
        return false;
      }

      int dmabuf_fd = -1;
      const int ret = drmPrimeHandleToFD(vgemFd, create.handle, DRM_CLOEXEC | DRM_RDWR, &dmabuf_fd);

      drm_mode_destroy_dumb destroy = {};
      destroy.handle = create.handle;
      drmIoctl(vgemFd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);

      if (ret < 0) {
        wlr_log_errno(WLR_ERROR, "exporting vgem buffer failed");
        return false;
      }

      int shm_fd = fcntl(dmabuf_fd, F_DUPFD_CLOEXEC, 3);
      if (shm_fd < 0) {
        wlr_log_errno(WLR_ERROR, "duplicating vgem buffer fd failed");
        close(dmabuf_fd);
        return false;
      }

      out.dmabufFd = dmabuf_fd;
      out.shmFd = shm_fd;
      out.stride = static_cast<int>(create.pitch);
      return true;
    }

    int openVgemNode() {
      DIR* dir = opendir("/dev/dri");
      if (dir == nullptr) {
        return -1;
      }
      int found = -1;
      while (const dirent* entry = readdir(dir)) {
        if (strncmp(entry->d_name, "card", 4) != 0) {
          continue;
        }
        const std::string path = std::string("/dev/dri/") + entry->d_name;
        const int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
          continue;
        }
        drmVersionPtr version = drmGetVersion(fd);
        const bool isVgem = version != nullptr && version->name != nullptr && strcmp(version->name, "vgem") == 0;
        if (version != nullptr) {
          drmFreeVersion(version);
        }
        if (isVgem) {
          found = fd;
          break;
        }
        close(fd);
      }
      closedir(dir);
      return found;
    }

    struct AlignedUdmabufBuffer {
      wlr_buffer base;
      wlr_dmabuf_attributes dmabuf;
      wlr_shm_attributes shm;
      bool hideDmabuf;
    };

    AlignedUdmabufBuffer* fromBuffer(wlr_buffer* wlr_buffer) {
      return reinterpret_cast<AlignedUdmabufBuffer*>(
          reinterpret_cast<char*>(wlr_buffer) - offsetof(AlignedUdmabufBuffer, base)
      );
    }

    AlignedUdmabufAllocator* fromAllocator(wlr_allocator* wlr_allocator) {
      return reinterpret_cast<AlignedUdmabufAllocator*>(
          reinterpret_cast<char*>(wlr_allocator) - offsetof(AlignedUdmabufAllocator, base)
      );
    }

    bool buffer_get_dmabuf(wlr_buffer* wlr_buffer, wlr_dmabuf_attributes* dmabuf) {
      AlignedUdmabufBuffer* buffer = fromBuffer(wlr_buffer);
      if (buffer->hideDmabuf) {
        return false;
      }
      *dmabuf = buffer->dmabuf;
      return true;
    }

    bool buffer_get_shm(wlr_buffer* wlr_buffer, wlr_shm_attributes* shm) {
      AlignedUdmabufBuffer* buffer = fromBuffer(wlr_buffer);
      *shm = buffer->shm;
      return true;
    }

    void buffer_destroy(wlr_buffer* wlr_buffer) {
      AlignedUdmabufBuffer* buffer = fromBuffer(wlr_buffer);
      wlr_buffer_finish(wlr_buffer);
      wlr_dmabuf_attributes_finish(&buffer->dmabuf);
      close(buffer->shm.fd);
      free(buffer);
    }

    const wlr_buffer_impl buffer_impl = {
        .destroy = buffer_destroy,
        .get_dmabuf = buffer_get_dmabuf,
        .get_shm = buffer_get_shm,
        .begin_data_ptr_access = nullptr,
        .end_data_ptr_access = nullptr,
    };

    wlr_buffer*
    allocator_create_buffer(wlr_allocator* wlr_allocator, int width, int height, const wlr_drm_format* format) {
      AlignedUdmabufAllocator* allocator = fromAllocator(wlr_allocator);
      const int minStride = fx_pixel_format_min_stride(format->format, width);
      if (minStride <= 0) {
        wlr_log(WLR_ERROR, "Unsupported pixel format 0x%" PRIX32, format->format);
        return nullptr;
      }
      long page_size = sysconf(_SC_PAGE_SIZE);
      if (page_size == -1) {
        wlr_log_errno(WLR_ERROR, "Failed to query page size");
        return nullptr;
      }
      auto* buffer = static_cast<AlignedUdmabufBuffer*>(calloc(1, sizeof(AlignedUdmabufBuffer)));
      if (buffer == nullptr) {
        return nullptr;
      }
      wlr_buffer_init(&buffer->base, &buffer_impl, width, height);

      const AlignedBufferLayout layout = alignedBufferLayout(minStride, height, page_size);

      SharedMemory memory;
      const bool created = allocator->vgem ? createVgemMemory(allocator->fd, layout.stride, layout.allocHeight, memory)
                                           : createUdmabufMemory(allocator->fd, layout.size, layout.stride, memory);
      if (!created) {
        free(buffer);
        return nullptr;
      }
      const int stride = memory.stride;
      const int dmabuf_fd = memory.dmabufFd;
      const int memfd = memory.shmFd;

      buffer->hideDmabuf = allocator->hideDmabuf;

      buffer->shm = {};
      buffer->shm.fd = memfd;
      buffer->shm.format = format->format;
      buffer->shm.width = width;
      buffer->shm.height = height;
      buffer->shm.stride = stride;
      buffer->shm.offset = 0;

      buffer->dmabuf = {};
      buffer->dmabuf.width = width;
      buffer->dmabuf.height = height;
      buffer->dmabuf.format = format->format;
      buffer->dmabuf.modifier = DRM_FORMAT_MOD_LINEAR;
      buffer->dmabuf.n_planes = 1;
      buffer->dmabuf.offset[0] = 0;
      buffer->dmabuf.stride[0] = static_cast<uint32_t>(stride);
      buffer->dmabuf.fd[0] = dmabuf_fd;

      return &buffer->base;
    }

    bool renderer_dmabuf_hook(wlr_buffer* wlr_buffer, wlr_dmabuf_attributes* dmabuf) {
      if (wlr_buffer->impl != &buffer_impl) {
        return false;
      }
      *dmabuf = fromBuffer(wlr_buffer)->dmabuf;
      return true;
    }

    void allocator_destroy(wlr_allocator* wlr_allocator) {
      AlignedUdmabufAllocator* allocator = fromAllocator(wlr_allocator);
      close(allocator->fd);
      free(allocator);
    }

    const wlr_allocator_interface allocator_impl = {
        .create_buffer = allocator_create_buffer,
        .destroy = allocator_destroy,
    };

    wlr_allocator* createAlignedUdmabufAllocator(wlr_backend* backend) {
      bool vgem = false;
      int fd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
      if (fd < 0) {
        fd = openVgemNode();
        if (fd < 0) {
          return nullptr;
        }
        vgem = true;
        wlr_log(WLR_INFO, "/dev/udmabuf is unavailable, allocating software buffers from vgem");
      }
      auto* allocator = static_cast<AlignedUdmabufAllocator*>(calloc(1, sizeof(AlignedUdmabufAllocator)));
      if (allocator == nullptr) {
        close(fd);
        return nullptr;
      }
      // A backend that cannot import dmabufs, such as a nested Wayland backend under WSLg, only offers shm formats, and
      // advertising dmabuf would make it hand back an empty format list.
      uint32_t caps = WLR_BUFFER_CAP_SHM;
      if (backend->buffer_caps & WLR_BUFFER_CAP_DMABUF) {
        caps |= WLR_BUFFER_CAP_DMABUF;
      }
      wlr_allocator_init(&allocator->base, &allocator_impl, caps);
      allocator->fd = fd;
      allocator->vgem = vgem;
      allocator->hideDmabuf = !(caps & WLR_BUFFER_CAP_DMABUF);
      return &allocator->base;
    }

  } // namespace

  wlr_allocator* createAllocator(wlr_backend* backend, wlr_renderer* renderer) {
    // A renderer that cannot use dmabufs reads its output back into ordinary shm buffers.
    if (!(renderer->render_buffer_caps & WLR_BUFFER_CAP_DMABUF)) {
      return wlr_allocator_autocreate(backend, renderer);
    }

    if (wantsAlignedSoftwareAllocator(wlr_backend_get_drm_fd(backend), wlr_renderer_get_drm_fd(renderer))) {
      if (wlr_allocator* alloc = createAlignedUdmabufAllocator(backend)) {
        // An shm-only allocator has no capability in common with a dmabuf-only renderer, which wlr_output_init_render
        // rejects. The renderer does draw into these buffers, as they are also dmabufs.
        if (!(alloc->buffer_caps & WLR_BUFFER_CAP_DMABUF)) {
          fx_buffer_dmabuf_hook = renderer_dmabuf_hook;
          renderer->render_buffer_caps |= WLR_BUFFER_CAP_SHM;
        }
        return alloc;
      }
    }

    return wlr_allocator_autocreate(backend, renderer);
  }

} // namespace umbriel
