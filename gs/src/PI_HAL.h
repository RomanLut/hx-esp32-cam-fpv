#pragma once

#include "IHAL.h"
#include <memory>
#include <functional>
#include <vector>

class PI_HAL : virtual public IHAL
{
public:
    PI_HAL();
    ~PI_HAL();

    bool init() override;
    void shutdown() override;
    
    void* get_window() override;
    void* get_main_context() override;
    void* lock_main_context() override;
    void unlock_main_context() override;

    ImVec2 get_display_size() const override;
    int get_refresh_rate() const override;
    void set_backlight(float brightness) override; //0..1
    void set_video_channel(unsigned int id, bool external) override;
    bool process() override;

    void add_render_callback(std::function<void()> func){
        render_callbacks.push_back(func);
    }
    void set_pointer_tap_callback(std::function<void(float, float)> func) override;

    void set_width( int w );
    void set_height( int h );
    void set_refresh_rate( int hz ) override;
    std::vector<DisplayVideoMode> get_video_modes() const override;
    void request_video_mode( const DisplayVideoMode& mode ) override;
    bool is_video_mode_change_pending() const override;
    void set_fullscreen( bool b );
    void set_vsync( bool b, bool apply );

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    std::vector<std::function<void()>> render_callbacks;

    bool init_display_dispmanx();
    bool init_display_sdl();
    bool init_display();

    void shutdown_display_dispmanx();
    void shutdown_display_sdl();
    void shutdown_display();
    
    bool update_display(); 
    void apply_requested_video_mode();
    void follow_video_rate();

    bool init_ts();
    void shutdown_ts();
    void update_ts();
    void queue_pointer_tap(float x, float y);
    void dispatch_pending_pointer_tap();
};
