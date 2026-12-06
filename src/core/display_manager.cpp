#include "display_manager.hpp"

#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <unistd.h>
#include <vector>

namespace nuc_display::core {

std::string error_to_string(DisplayError err) {
    switch (err) {
        case DisplayError::DrmOpenFailed: return "DrmOpenFailed";
        case DisplayError::DrmResourcesFailed: return "DrmResourcesFailed";
        case DisplayError::DrmConnectorFailed: return "DrmConnectorFailed";
        case DisplayError::DrmEncoderFailed: return "DrmEncoderFailed";
        case DisplayError::DrmCrtcFailed: return "DrmCrtcFailed";
        case DisplayError::GbmDeviceFailed: return "GbmDeviceFailed";
        case DisplayError::GbmSurfaceFailed: return "GbmSurfaceFailed";
        case DisplayError::EglDisplayFailed: return "EglDisplayFailed";
        case DisplayError::EglInitializeFailed: return "EglInitializeFailed";
        case DisplayError::EglConfigFailed: return "EglConfigFailed";
        case DisplayError::EglContextFailed: return "EglContextFailed";
        case DisplayError::EglSurfaceFailed: return "EglSurfaceFailed";
        case DisplayError::DrmMasterFailed: return "DrmMasterFailed (Permission Denied or Contention)";
        default: return "Unknown Error";
    }
}

std::expected<std::unique_ptr<DisplayManager>, DisplayError> DisplayManager::create() {
    auto dm = std::unique_ptr<DisplayManager>(new DisplayManager());

    if (auto res = dm->init_drm(); !res) return std::unexpected(res.error());
    if (auto res = dm->init_gbm(); !res) return std::unexpected(res.error());
    if (auto res = dm->init_egl(); !res) return std::unexpected(res.error());

    return dm;
}

DisplayManager::~DisplayManager() {
    if (saved_crtc_ && drm_fd_ >= 0 && drm_connector_) {
        if (saved_crtc_->buffer_id != 0) {
            drmModeSetCrtc(drm_fd_, saved_crtc_->crtc_id, saved_crtc_->buffer_id,
                           saved_crtc_->x, saved_crtc_->y,
                           &drm_connector_->connector_id, 1, &saved_crtc_->mode);
        } else {
            shutdown_display();
        }
        drmModeFreeCrtc(saved_crtc_);
        saved_crtc_ = nullptr;
    } else {
        shutdown_display();
    }

    // Clean up EGL
    if (egl_display_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (egl_surface_ != EGL_NO_SURFACE) eglDestroySurface(egl_display_, egl_surface_);
        if (egl_context_ != EGL_NO_CONTEXT) eglDestroyContext(egl_display_, egl_context_);
        eglTerminate(egl_display_);
    }

    // Clean up GBM
    if (current_bo_) {
        drmModeRmFB(drm_fd_, current_fb_);
        gbm_surface_release_buffer(gbm_surface_, current_bo_);
    }
    if (next_bo_) {
        drmModeRmFB(drm_fd_, next_fb_);
        gbm_surface_release_buffer(gbm_surface_, next_bo_);
    }
    if (gbm_surface_) gbm_surface_destroy(gbm_surface_);
    if (gbm_dev_) gbm_device_destroy(gbm_dev_);

    // Clean up DRM
    if (drm_encoder_) drmModeFreeEncoder(drm_encoder_);
    if (drm_connector_) drmModeFreeConnector(drm_connector_);
    if (drm_resources_) drmModeFreeResources(drm_resources_);
    if (drm_fd_ >= 0) close(drm_fd_);
}

void DisplayManager::shutdown_display() {
    if (drm_fd_ >= 0 && crtc_id_ > 0) {
        drmModeSetCrtc(drm_fd_, crtc_id_, 0, 0, 0, nullptr, 0, nullptr);
    }
}

void DisplayManager::set_power_save(bool enable) {
    if (enable) {
        if (!display_blanked_) {
            std::cout << "[Display] Entering power save: blanking screen.\n";
            if (drm_fd_ >= 0 && crtc_id_ > 0) {
                drmModeSetCrtc(drm_fd_, crtc_id_, 0, 0, 0, nullptr, 0, nullptr);
            }
            display_blanked_ = true;
        }
    } else {
        if (display_blanked_) {
            std::cout << "[Display] Leaving power save: restoring screen.\n";
            if (drm_fd_ >= 0 && crtc_id_ > 0 && current_fb_ > 0 && drm_connector_) {
                if (drmModeSetCrtc(drm_fd_, crtc_id_, current_fb_, 0, 0, &drm_connector_->connector_id, 1, &mode_)) {
                    std::cerr << "[Display] Failed to restore CRTC: " << std::strerror(errno) << "\n";
                }
            }
            display_blanked_ = false;
        }
    }
}

std::expected<void, DisplayError> DisplayManager::init_drm() {
    for (int i = 0; i < 10; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        drm_fd_ = open(path, O_RDWR | O_CLOEXEC);
        if (drm_fd_ >= 0) {
            drm_resources_ = drmModeGetResources(drm_fd_);
            if (drm_resources_ && drm_resources_->count_connectors > 0) {
                std::cout << "Successfully opened " << path << " (connectors: " << drm_resources_->count_connectors << ")" << std::endl;
                break;
            }
            if (drm_resources_) {
                drmModeFreeResources(drm_resources_);
                drm_resources_ = nullptr;
            }
            close(drm_fd_);
            drm_fd_ = -1;
        }
    }

    if (drm_fd_ < 0 || !drm_resources_) {
        return std::unexpected(DisplayError::DrmOpenFailed);
    }

    bool connected = false;
    for (int i = 0; i < drm_resources_->count_connectors; i++) {
        drmModeConnector* conn = drmModeGetConnector(drm_fd_, drm_resources_->connectors[i]);
        if (!conn) continue;

        if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            std::cout << "  - Connector " << i << " is CONNECTED with " << conn->count_modes << " modes." << std::endl;
            drm_connector_ = conn;
            mode_ = conn->modes[0];
            connected = true;
            break;
        } else {
            std::cout << "  - Connector " << i << " status: " << (conn->connection == DRM_MODE_CONNECTED ? "Connected (no modes)" : "Disconnected") << std::endl;
        }
        drmModeFreeConnector(conn);
    }

    if (!connected) return std::unexpected(DisplayError::DrmConnectorFailed);

    std::cout << "Found Display! " << mode_.hdisplay << "x" << mode_.vdisplay << std::endl;

    if (drmSetMaster(drm_fd_) != 0) {
        std::cerr << "  - Fatal: Failed to set DRM master: " << std::strerror(errno) << "\n";
        return std::unexpected(DisplayError::DrmMasterFailed);
    }
    std::cout << "  - Successfully acquired DRM master." << std::endl;

    uint32_t enc_id = 0;
    if (drm_connector_->encoder_id != 0) {
        enc_id = drm_connector_->encoder_id;
    } else if (drm_connector_->count_encoders > 0) {
        enc_id = drm_connector_->encoders[0];
    } else {
        return std::unexpected(DisplayError::DrmEncoderFailed);
    }

    drm_encoder_ = drmModeGetEncoder(drm_fd_, enc_id);
    if (!drm_encoder_) return std::unexpected(DisplayError::DrmEncoderFailed);

    crtc_id_ = drm_encoder_->crtc_id;
    if (!crtc_id_) {
        for (int i = 0; i < drm_resources_->count_crtcs && i < 32; i++) {
            if (drm_encoder_->possible_crtcs & (1u << i)) {
                crtc_id_ = drm_resources_->crtcs[i];
                break;
            }
        }
    }
    if (!crtc_id_) return std::unexpected(DisplayError::DrmCrtcFailed);

    saved_crtc_ = drmModeGetCrtc(drm_fd_, crtc_id_);
    return {};
}

std::expected<void, DisplayError> DisplayManager::init_gbm() {
    gbm_dev_ = gbm_create_device(drm_fd_);
    if (!gbm_dev_) return std::unexpected(DisplayError::GbmDeviceFailed);

    std::cout << "  - GBM Backend: " << gbm_device_get_backend_name(gbm_dev_) << std::endl;

    drm_magic_t magic;
    if (drmGetMagic(drm_fd_, &magic) == 0) {
        if (drmAuthMagic(drm_fd_, magic) != 0) {
            std::cout << "  - Warning: Could not authenticate DRM magic (might not be master)" << std::endl;
        }
    }

    if (!gbm_device_is_format_supported(gbm_dev_, GBM_FORMAT_ARGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING)) {
        std::cout << "  - WARNING: GBM_FORMAT_ARGB8888 not supported for scanout+rendering." << std::endl;
    }

    std::cout << "  - gbm_surface_create (ARGB8888, " << mode_.hdisplay << "x" << mode_.vdisplay << ")..." << std::endl;
    gbm_format_ = GBM_FORMAT_ARGB8888;
    gbm_surface_ = gbm_surface_create(gbm_dev_,
                                      mode_.hdisplay,
                                      mode_.vdisplay,
                                      GBM_FORMAT_ARGB8888,
                                      GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);

    if (!gbm_surface_) {
        std::cout << "  - Retrying gbm_surface_create with XRGB8888..." << std::endl;
        gbm_format_ = GBM_FORMAT_XRGB8888;
        gbm_surface_ = gbm_surface_create(gbm_dev_,
                                          mode_.hdisplay,
                                          mode_.vdisplay,
                                          GBM_FORMAT_XRGB8888,
                                          GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    }

    if (!gbm_surface_) {
        std::cout << "  - Retrying gbm_surface_create with no flags (only RENDERING)..." << std::endl;
        gbm_format_ = GBM_FORMAT_XRGB8888;
        gbm_surface_ = gbm_surface_create(gbm_dev_,
                                          mode_.hdisplay,
                                          mode_.vdisplay,
                                          GBM_FORMAT_XRGB8888,
                                          GBM_BO_USE_RENDERING);
    }

    if (!gbm_surface_) return std::unexpected(DisplayError::GbmSurfaceFailed);

    return {};
}

std::expected<void, DisplayError> DisplayManager::init_egl() {
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");

    if (get_platform_display) {
        egl_display_ = get_platform_display(EGL_PLATFORM_GBM_KHR, reinterpret_cast<void*>(gbm_dev_), nullptr);
    } else {
        egl_display_ = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(gbm_dev_));
    }

    if (egl_display_ == EGL_NO_DISPLAY) return std::unexpected(DisplayError::EglDisplayFailed);

    if (!eglInitialize(egl_display_, nullptr, nullptr)) {
        return std::unexpected(DisplayError::EglInitializeFailed);
    }
    eglBindAPI(EGL_OPENGL_ES_API);

    EGLint config_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };

    EGLint num_configs = 0;
    eglChooseConfig(egl_display_, config_attribs, nullptr, 0, &num_configs);
    if (num_configs == 0) return std::unexpected(DisplayError::EglConfigFailed);

    std::vector<EGLConfig> configs(num_configs);
    eglChooseConfig(egl_display_, config_attribs, configs.data(), num_configs, &num_configs);

    bool found_config = false;
    for (int i = 0; i < num_configs; i++) {
        EGLint visual_id = 0;
        if (eglGetConfigAttrib(egl_display_, configs[i], EGL_NATIVE_VISUAL_ID, &visual_id)) {
            if (visual_id == static_cast<EGLint>(gbm_format_)) {
                egl_config_ = configs[i];
                found_config = true;
                break;
            }
        }
    }

    if (!found_config) {
        for (int i = 0; i < num_configs; i++) {
            EGLint visual_id = 0;
            if (eglGetConfigAttrib(egl_display_, configs[i], EGL_NATIVE_VISUAL_ID, &visual_id) &&
                visual_id == GBM_FORMAT_XRGB8888) {
                egl_config_ = configs[i];
                found_config = true;
                break;
            }
        }
    }

    if (!found_config) {
        egl_config_ = configs[0];
    }

    EGLint context_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };

    egl_context_ = eglCreateContext(egl_display_, egl_config_, EGL_NO_CONTEXT, context_attribs);
    if (egl_context_ == EGL_NO_CONTEXT) return std::unexpected(DisplayError::EglContextFailed);

    egl_surface_ = eglCreateWindowSurface(egl_display_, egl_config_, reinterpret_cast<EGLNativeWindowType>(gbm_surface_), nullptr);
    if (egl_surface_ == EGL_NO_SURFACE) return std::unexpected(DisplayError::EglSurfaceFailed);

    if (!eglMakeCurrent(egl_display_, egl_surface_, egl_surface_, egl_context_)) {
        return std::unexpected(DisplayError::EglContextFailed);
    }

    eglSwapInterval(egl_display_, 0);

    return {};
}

void DisplayManager::page_flip_handler(int fd, unsigned int /*frame*/, unsigned int /*sec*/, unsigned int /*usec*/, void* data) {
    auto dm = static_cast<DisplayManager*>(data);

    if (dm->current_bo_) {
        drmModeRmFB(fd, dm->current_fb_);
        gbm_surface_release_buffer(dm->gbm_surface_, dm->current_bo_);
    }

    dm->current_bo_ = dm->next_bo_;
    dm->current_fb_ = dm->next_fb_;
    dm->next_bo_ = nullptr;
    dm->next_fb_ = 0;

    dm->waiting_for_flip_ = false;
}

void DisplayManager::swap_buffers() {
    eglSwapBuffers(egl_display_, egl_surface_);
}

bool DisplayManager::page_flip() {
    if (waiting_for_flip_) {
        process_drm_events(50);
        if (waiting_for_flip_) {
            return false;
        }
    }

    struct gbm_bo* bo = gbm_surface_lock_front_buffer(gbm_surface_);
    if (!bo) {
        std::cerr << "Failed to lock front buffer\n";
        return false;
    }

    uint32_t handle = gbm_bo_get_handle(bo).u32;
    uint32_t pitch = gbm_bo_get_stride(bo);

    uint32_t fb = 0;
    if (drmModeAddFB(drm_fd_, mode_.hdisplay, mode_.vdisplay, 24, 32, pitch, handle, &fb)) {
        std::cerr << "Failed to create DRM Framebuffer: " << std::strerror(errno) << "\n";
        gbm_surface_release_buffer(gbm_surface_, bo);
        return false;
    }

    if (!current_bo_) {
        if (drmModeSetCrtc(drm_fd_, crtc_id_, fb, 0, 0, &drm_connector_->connector_id, 1, &mode_)) {
            std::cerr << "Failed to set CRTC: " << std::strerror(errno) << "\n";
            drmModeRmFB(drm_fd_, fb);
            gbm_surface_release_buffer(gbm_surface_, bo);
            return false;
        }
        current_bo_ = bo;
        current_fb_ = fb;
    } else {
        next_bo_ = bo;
        next_fb_ = fb;
        if (drmModePageFlip(drm_fd_, crtc_id_, fb, DRM_MODE_PAGE_FLIP_EVENT, this)) {
            std::cerr << "Page flip failed: " << std::strerror(errno) << "\n";
            drmModeRmFB(drm_fd_, fb);
            gbm_surface_release_buffer(gbm_surface_, bo);
            next_bo_ = nullptr;
            next_fb_ = 0;
            return false;
        }
        waiting_for_flip_ = true;
    }

    return true;
}

void DisplayManager::process_drm_events(int timeout_ms) {
    drmEventContext evctx = {};
    evctx.version = DRM_EVENT_CONTEXT_VERSION;
    evctx.page_flip_handler = page_flip_handler;

    struct pollfd pfd = { .fd = drm_fd_, .events = POLLIN, .revents = 0 };

    while (waiting_for_flip_) {
        int ret = poll(&pfd, 1, timeout_ms);
        if (ret > 0) {
            drmHandleEvent(drm_fd_, &evctx);
        } else if (ret < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

} // namespace nuc_display::core
