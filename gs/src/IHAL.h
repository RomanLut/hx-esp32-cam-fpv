#pragma once

#include "imgui.h"
#include <functional>
#include <vector>

#include "gs_display_mode.h"

class IHAL
{
public:
    virtual ~IHAL() = default;

    virtual bool init() = 0;
    virtual void shutdown() = 0;

    virtual void* get_window() = 0;
    virtual void* get_main_context() = 0;
    virtual void* lock_main_context() = 0;
    virtual void unlock_main_context() = 0;

    virtual ImVec2 get_display_size() const = 0;
    virtual int get_refresh_rate() const = 0; //Hz, 0 if unknown
    virtual void set_backlight(float brightness) = 0; //0..1
    // external: id is a GL_TEXTURE_EXTERNAL_OES texture. Passed with the id so that
    // both always describe the same texture for the whole frame.
    virtual void set_video_channel(unsigned int id, bool external)=0;
    virtual void add_render_callback(std::function<void()> func)=0;
    virtual void set_pointer_tap_callback(std::function<void(float, float)> func)=0;
    virtual bool process() = 0;

    virtual void set_width( int w ) = 0;
    virtual void set_height( int h ) = 0;
    //before init(): wanted refresh rate, 0 for the highest
    virtual void set_refresh_rate( int hz ) = 0;
    //modes the display can switch to while running, empty if it cannot
    virtual std::vector<DisplayVideoMode> get_video_modes() const = 0;
    //switches at the start of the next process()
    virtual void request_video_mode( const DisplayVideoMode& mode ) = 0;
    virtual bool is_video_mode_change_pending() const = 0;
    virtual void set_fullscreen( bool b ) = 0;
    virtual void set_vsync( bool b, bool apply ) = 0;
};
