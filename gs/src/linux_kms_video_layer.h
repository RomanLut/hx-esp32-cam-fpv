#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "../../components/common/Clock.h"
#include "gs_display_mode.h"
#include "gs_lens_correction_shared.h"
#include "gs_linux_dmabuf_frame.h"
#include "gs_shared_state.h"
#include "gs_video_rate.h"
#include "gs_yuv_picture.h"

struct SDL_Window;

// Shows video on its own display controller layer (DRM plane) under the OSD, without the
// GPU. The CPU JPEG decoder's rows, those of analog video and the pictures of FFmpeg's software decoder are copied into a
// scanout buffer; a hardware decoder's NV12 buffer (OpenIPC) is scanned out in place. The display controller scales the video,
// converts YUV and composes it with the OSD, which the GPU renders into another buffer.
// Not every one can turn a picture by 180 degrees, so for Image Flip the rows are turned while they are copied; a decoder
// buffer is turned by the display controller of the Raspberry Pi. None can
// correct the lens: for the JPEG decoder's rows two threads can do that instead of the copy, and a decoder buffer that
// the CPU can read is corrected into a scanout buffer.
// Radxa ZERO 3 (RK3566): video on Esmart0, OSD on the primary plane SDL used.
// VR mode on the Raspberry Pi: the CPU copies every picture twice, side by side, see VrCanvas. The settings of the VR mode
// are part of that copy, so a picture that stays on the screen has to be copied again when they change.
//
// While active, this module owns the display: a presenter thread wakes shortly before each
// vblank and commits the newest video buffer and the newest finished OSD together (a CRTC
// takes only one atomic commit per vblank, so separate video and OSD flips would halve
// each other's rate). SDL_GL_SwapWindow must not be called until setEnabled(false) returned.
//
// setMode() switches the display's mode while the GS runs. After the first call SDL cannot
// present any more, and the layer also shows the pictures of the GPU path (endPicture).
namespace gs::kms
{

//===================================================================================
//===================================================================================
// How the video frame is placed on the screen (GS Display -> Screen settings).
struct VideoLayerLayout
{
    ScreenAspectRatio screen_aspect = ScreenAspectRatio::LETTERBOX;
    float zoom = 1.0f;
    // A picture for each eye, moved towards the middle by this share of half the screen.
    bool vr = false;
    float vr_separation = 0.0f;

    bool operator==(const VideoLayerLayout& other) const
    {
        return screen_aspect == other.screen_aspect && zoom == other.zoom && vr == other.vr && vr_separation == other.vr_separation;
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
    // Render thread: turns the pictures that begin from now on by 180 degrees. Decoder buffers are not
    // copied, so with this they need the GPU if the display controller cannot turn them, see supportsDmabuf().
    void setImageFlip(bool flip);
    // Render thread: the lens correction of the pictures that begin from now on, of the JPEG decoder and in decoder
    // buffers the CPU can read.
    void setLensCorrection(const gs::render::LensCorrectionParams& params);
    // Render thread: whether the layer can show the VR mode at all, and with these settings a picture of this size (squeezed:
    // 4:3 pixels for 16:9). Otherwise the GPU has to.
    bool supportsVr() const;
    bool fitsVr(const VideoLayerLayout& layout, int width, int height, bool squeezed) const;

    // Modes of 1280x720 and 1920x1080 the display offers; empty when the mode cannot be changed.
    const std::vector<DisplayVideoMode>& modes() const;
    // The mode in use.
    DisplayVideoMode mode() const;
    // Render thread, GL context current, outside beginOsd(): switches to one of modes() and
    // blocks meanwhile. False when the display refuses it; then nothing changes.
    // automatic says that followVideo() will be called from now on.
    bool setMode(const DisplayVideoMode& mode, bool automatic);
    // Render thread, like setMode(), before every frame while the refresh rate is on Auto: switches to the rate that suits
    // the camera. An analog camera (59.94 Hz for NTSC, 50 Hz for PAL) or a Walksnail Avatar one is also kept in step with the display then, where the
    // hardware can do it, which saves up to a refresh of waiting. Returns at once when there is nothing to do.
    void followVideo(const gs::display::LiveVideoRate::Rate& video);
    // The same while the user has chosen a refresh rate: goes back to exactly this rate.
    void keepRate();
    // Any thread: every picture gets a refresh of its own (Auto / Even motion), which delays the video by up to one refresh.
    // Otherwise only the newest one is shown.
    void setEvenMotion(bool even);
    // The mode was changed: SDL_GL_SwapWindow must not be called for the rest of the run.
    bool presentsAll() const;

    // Render thread: binds the next OSD render target (transparent black is the caller's
    // clear). Row 0 of the target is the TOP screen line, i.e. GL output must be mirrored.
    bool beginOsd();
    // content is any number that differs for OSDs that look different.
    void endOsd(const VideoLayerLayout& layout, uint64_t content);
    // Before beginOsd(): the last OSD had the same content and is still there, so skip this one.
    bool osdIsShown(uint64_t content, const VideoLayerLayout& layout) const;
    // Any thread: whether somebody uses the menu, which then does not wait for the video, see PlaneTurns.
    void setMenuInUse(bool in_use);
    // Only when presentsAll(): instead of endOsd(), for a complete picture of the GPU path,
    // drawn in GL's own orientation. Waits until it is on screen and returns when that was;
    // false when it did not appear in time.
    bool endPicture(TimePoint& shown);
    // Any thread: blanks the video until the next frame (transport switch, playback).
    void hideVideo();

    // Decoder worker. beginFrame returns false when the frame does not go to the layer.
    bool beginFrame(uint32_t frame_id, int width, int height, int stride);
    // Decoder worker or its postprocessing thread: the first `rows` rows are final.
    // The pixels have to stay until finishFrame() or abortFrame().
    void rowsReady(const uint8_t* pixels, int rows);
    void finishFrame();
    void abortFrame();

    // The same for analog video, on another thread than the decoder worker: RGB888 without gaps between
    // the rows. The picture is shown at the next vblank after showAnalog(), never a part of it.
    bool beginAnalog(int width, int height, bool squeezed);
    void analogRowsReady(const uint8_t* pixels, int rows);
    void showAnalog(uint32_t frame_id);
    void abortAnalog();
    // Instead of the first two for a picture in planes, whose rows get this change while they are copied.
    bool beginAnalogYuv(const gs::YuvPicture& picture, const gs::YuvChange& change);
    void analogYuvRowsReady(int rows);

    // Any thread: whether the layer can show pictures in planes with these colours, copied into its buffers.
    bool supportsYuv(gs::YuvMatrix matrix, bool full_range) const;
    // Decoder output thread: copies a complete picture, which is shown at the next vblank. False when the layer does not
    // take it.
    bool showYuv(const gs::YuvPicture& picture, uint32_t frame_id);

    // Render thread: whether the picture on the screen was copied for other VR settings than the present ones, and no newer
    // one follows. Then one of the next two makes a new copy, or showDmabuf().
    bool needsNewCopy(uint32_t frame_id) const;
    void copyRgbAgain(const uint8_t* pixels, int width, int height, bool squeezed, bool analog, uint32_t frame_id);
    void copyYuvAgain(const gs::YuvPicture& picture, const gs::YuvChange& change, bool analog, uint32_t frame_id);

    // Any thread: whether the layer can show this decoder buffer (the plane reads NV12, has
    // the stream's YUV conversion and can turn it if Image Flip is on, and the display driver refused no buffer so far).
    bool supportsDmabuf(const LinuxDmabufFrame& frame) const;
    // Decoder output thread: shows a complete decoder buffer at the next vblank and keeps it
    // until another frame has replaced it on screen. With lens correction or in the VR mode another thread makes a copy that
    // is shown. False when the layer does not take it.
    bool showDmabuf(std::shared_ptr<const LinuxDmabufFrame> frame, uint32_t frame_id);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// The GS has one display, so one layer.
VideoLayer& videoLayer();

}
