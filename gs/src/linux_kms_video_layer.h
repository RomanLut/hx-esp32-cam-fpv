#pragma once

#include <cstdint>
#include <memory>

#include "gs_linux_dmabuf_frame.h"
#include "gs_shared_state.h"

struct SDL_Window;

// Shows video on its own display controller layer (DRM plane) under the OSD, without the
// GPU. The CPU JPEG decoder's rows are copied into a scanout buffer; a hardware decoder's
// NV12 buffer (OpenIPC) is scanned out in place. The display controller scales the video,
// converts YUV and composes it with the OSD, which the GPU renders into another buffer.
// Radxa ZERO 3 (RK3566): video on Esmart0, OSD on the primary plane SDL used.
//
// While active, this module owns the display: a presenter thread wakes shortly before each
// vblank and commits the newest video buffer and the newest finished OSD together (a CRTC
// takes only one atomic commit per vblank, so separate video and OSD flips would halve
// each other's rate). SDL_GL_SwapWindow must not be called until setEnabled(false) returned.
namespace gs::kms
{

//===================================================================================
//===================================================================================
// How the video frame is placed on the screen (GS Display -> Screen settings).
struct VideoLayerLayout
{
    ScreenAspectRatio screen_aspect = ScreenAspectRatio::LETTERBOX;
    float zoom = 1.0f;

    bool operator==(const VideoLayerLayout& other) const
    {
        return screen_aspect == other.screen_aspect && zoom == other.zoom;
    }
};

//===================================================================================
//===================================================================================
// The video layer: scanout buffers, OSD render targets and the presenter thread.
class VideoLayer
{
public:
    VideoLayer();
    ~VideoLayer();

    // Render thread, GL context current, before anything else opens the DRM device.
    // False when the display has no plane that can scale RGB888 (or is not KMSDRM).
    bool init(SDL_Window* window, int display_width, int display_height);

    // Render thread. Returns true when the layer is presenting (enabled and working).
    bool setEnabled(bool enabled);
    bool active() const;
    // Render thread: binds the next OSD render target (transparent black is the caller's
    // clear). Row 0 of the target is the TOP screen line, i.e. GL output must be mirrored.
    bool beginOsd();
    void endOsd(const VideoLayerLayout& layout);
    // Any thread: blanks the video until the next frame (transport switch, playback).
    void hideVideo();

    // Decoder worker. beginFrame returns false when the frame does not go to the layer.
    bool beginFrame(uint32_t frame_id, int width, int height, int stride);
    // Decoder worker or its postprocessing thread: the first `rows` rows are final.
    void rowsReady(const uint8_t* pixels, int rows);
    void finishFrame();
    void abortFrame();

    // Any thread: whether the layer can show this decoder buffer (the plane reads NV12, has
    // the stream's YUV conversion, and the display driver refused no buffer so far).
    bool supportsDmabuf(const LinuxDmabufFrame& frame) const;
    // Decoder output thread: shows a complete decoder buffer at the next vblank and keeps it
    // until another frame has replaced it on screen. False when the layer does not take it.
    bool showDmabuf(std::shared_ptr<const LinuxDmabufFrame> frame, uint32_t frame_id);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// The GS has one display, so one layer.
VideoLayer& videoLayer();

}
