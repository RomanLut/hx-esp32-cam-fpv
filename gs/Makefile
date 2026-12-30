# output binary
BIN := gs
IMGUI_DIR = ../components_gs/imgui/
SRCS := src/main.cpp \
	../components_gs/shared/core/gs_protocol.cpp \
	../components_gs/shared/core/gs_session_core.cpp \
	../components_gs/shared/core/osd_menu_common.cpp \
	../components_gs/shared/core/osd_menu_controller.cpp \
	../components_gs/shared/core/osd_menu_imgui_shared.cpp \
	../components_gs/shared/core/menu_keyboard.cpp \
	../components_gs/shared/core/stats_panel_shared.cpp \
	../components_gs/shared/core/transport_manager_base.cpp \
	../components_gs/shared/core/transport_globals.cpp \
	../components_gs/shared/core/transport_kind.cpp \
	../components_gs/shared/core/video_frame_assembler.cpp \
	../components_gs/shared/core/tx_fec_block_encoder.cpp \
	../components_gs/shared/flight_osd.cpp \
	../components_gs/shared/gs_recordings_storage.cpp \
	../components_gs/shared/gs_playback_manager.cpp \
	../components_gs/shared/gs_mp4_playback.cpp \
	../components_gs/shared/gs_asset_loader.cpp \
	../components_gs/shared/gs_stub_transport.cpp \
	../components_gs/shared/gs_test_transport.cpp \
	../components_gs/shared/gs_wifi_scan_transport.cpp \
	../components_gs/shared/gs_wifi_scan_model.cpp \
	../components_gs/shared/gs_wifi_scan_screen.cpp \
	../components_gs/shared/gs_analog_decoder.cpp \
	../components_gs/shared/gs_analog_enlarger.cpp \
	../components_gs/shared/gs_analog_painter.cpp \
	../components_gs/shared/gs_analog_radio.cpp \
	../components_gs/shared/gs_analog_recorder.cpp \
	../components_gs/shared/gs_analog_sample_recorder.cpp \
	../components_gs/shared/gs_analog_search.cpp \
	../components_gs/shared/gs_avatar_settings.cpp \
	../components_gs/shared/gs_avatar_statistics.cpp \
	../components_gs/shared/gs_analog_search_screen.cpp \
	../components_gs/shared/gs_analog_statistics.cpp \
	../components_gs/shared/gs_stalled_picture.cpp \
	../components_gs/shared/gs_spectrum_dsp.cpp \
	../components_gs/shared/gs_spectrum_model.cpp \
	../components_gs/shared/gs_spectrum_screen.cpp \
	../components_gs/shared/gs_spectrum_still.cpp \
	../components_gs/shared/gs_spectrum_sweep.cpp \
	../components_gs/shared/gs_link_quality_sampler.cpp \
	../components_gs/shared/gs_top_overlay_shared.cpp \
	../components_gs/shared/gs_no_video_background.cpp \
	../components_gs/shared/gs_camera_calibration_shared.cpp \
	../components_gs/shared/gs_video_stabilization_shared.cpp \
	../components_gs/shared/gs_lens_correction_shared.cpp \
	../components_gs/shared/gs_lens_correction_cpu.cpp \
	../components_gs/shared/gs_nv12_picture.cpp \
	../components_gs/shared/gs_yuv_picture.cpp \
	../components_gs/shared/gs_video_layout_shared.cpp \
	../components_gs/shared/gs_vr_canvas.cpp \
	../components_gs/shared/gs_video_shader_renderer.cpp \
	../components_gs/shared/gs_jpeg_dct_postprocessing.cpp \
	src/gs_linux_bootstrap.cpp \
	src/gs_linux_recordings_storage.cpp \
	src/gs_linux_playback_manager.cpp \
	src/gs_linux_render_helpers.cpp \
	src/gs_linux_runtime_loop.cpp \
	src/linux_apfpv_transport.cpp \
	src/gs_linux_startup.cpp \
	src/gs_linux_log_limit.cpp \
	src/gs_linux_log_writer.cpp \
	src/gs_linux_runtime_sink.cpp \
	src/gs_linux_udp_broadcast.cpp \
	../components_gs/shared/gs_runtime_config.cpp \
	../components_gs/shared/gs_runtime_core.cpp \
	../components_gs/shared/gs_runtime_event_pipeline.cpp \
	../components_gs/shared/gs_runtime_event_flow.cpp \
	../components_gs/shared/gs_runtime_globals.cpp \
	../components_gs/shared/gs_runtime_menu_ui.cpp \
	../components_gs/shared/gs_runtime_protocol.cpp \
	../components_gs/shared/gs_runtime_state.cpp \
	../components_gs/shared/gs_runtime_sync.cpp \
	../components_gs/shared/gs_runtime_video_flow.cpp \
	../components_gs/shared/settings_storage.cpp \
	../components_gs/shared/gs_openipc_config.cpp \
	../components_gs/utils/lodepng.cpp \
	../components_gs/utils/utils.cpp \
	../components/common/util.cpp \
	../components_gs/shared/fontwalksnail.cpp \
	src/PI_HAL.cpp \
	src/linux_kms_present_tracker.cpp \
	src/linux_kms_video_layer.cpp \
	src/linux_display_clock.cpp \
	src/linux_v4l2.cpp \
	src/linux_dma_heap.cpp \
	src/linux_h264_encoder.cpp \
	src/linux_h264_decoder.cpp \
	src/gs_linux_gpu_clock.cpp \
	../components_gs/shared/gs_latency_trace.cpp \
	../components_gs/shared/gs_jpeg_stream_decoder.cpp \
	../components_gs/shared/gs_jpeg_cpu_deblock.cpp \
	src/gs_linux_video_decoder.cpp \
	src/dct_calibration.cpp \
	../components_gs/utils/radiotap/radiotap.cpp \
	../components/common/crc.cpp \
	../components/common/fec.cpp \
	../components/common/fec_block_decoder.cpp \
	../components/common/avi.cpp \
	../components/common/packets.cpp \
	../components/common/wifi_channels.cpp \
	../components/common/packet_filter.cpp \
	../components/common/jpeg_parser.cpp \
	../components/common/hx_mavlink_parser.cpp \
	../components_gs/fmt/format.cc \
	../components_gs/fmt/os.cc \
	src/gs_linux_runtime_platform_services.cpp \
	src/gs_linux_osd_font_storage.cpp \
	src/linux_serial_telemetry.cpp \
	src/gpio_buttons.cpp \
	src/cpu_temp.cpp \
	../components_gs/shared/frame_packets_debug.cpp \
	../components_gs/mcp/gs_mcp_server.cpp
	

SRCS += $(IMGUI_DIR)/imgui.cpp $(IMGUI_DIR)/imgui_demo.cpp $(IMGUI_DIR)/imgui_draw.cpp $(IMGUI_DIR)/imgui_tables.cpp $(IMGUI_DIR)/imgui_widgets.cpp
SRCS += $(IMGUI_DIR)/backends/imgui_impl_sdl2.cpp $(IMGUI_DIR)/backends/imgui_impl_opengl3.cpp
SRCS += $(IMGUI_DIR)/misc/freetype/imgui_freetype.cpp

# files included in the tarball generated by 'make dist' (e.g. add LICENSE file)
DISTFILES := $(BIN)

# filename of the tar archive generated by 'make dist'
DISTOUTPUT := $(BIN).tar.gz

# intermediate directory for generated object files
OBJDIR := build/.o
# intermediate directory for generated dependency files
DEPDIR := build/.d

# object files, auto generated from source files
OBJS := $(patsubst %,$(OBJDIR)/%.o,$(basename $(SRCS)))
# dependency files, auto generated from source files
DEPS := $(patsubst %,$(DEPDIR)/%.d,$(basename $(SRCS)))

# compilers (at least gcc and clang) don't create the subdirectories automatically
$(shell mkdir -p $(dir $(OBJS)) >/dev/null)
$(shell mkdir -p $(dir $(DEPS)) >/dev/null)

# C compiler
CC := gcc
# C++ compiler
CXX := g++
# linker
LD := g++
# tar
TAR := tar

# Bundled libjpeg-turbo 3.1.2 (OpenCV/OpenCV/3rdparty/libjpeg-turbo, the copy the Android
# GS also uses) replaces the system TurboJPEG library: the streaming decoder needs the
# libjpeg API with a suspending data source, which TurboJPEG does not expose. It is built
# with CMake from components_gs/libjpeg_turbo (Neon SIMD on aarch64 / 32-bit Arm).
LJT_SOURCE_DIR := ../components_gs/libjpeg_turbo
LJT_BUILD_DIR := build/libjpeg-turbo
LJT_LIB := $(LJT_BUILD_DIR)/libgs_libjpeg_turbo.a

INCLUDE  := -Isrc \
	-I$(LJT_BUILD_DIR)/gs_libjpeg_turbo \
	-I../OpenCV/OpenCV/3rdparty/libjpeg-turbo/src \
	-I../components_gs \
	-I../components_gs/shared \
	-I../components_gs/utils \
	-I../components/common \
	-I/usr/include/ \
	-I/usr/include/freetype2 \
	-I/usr/include/libdrm \
	-I$(IMGUI_DIR) \
	-I$(IMGUI_DIR)/backends

# Debug flags
DEBUG_FLAGS := -g -O0 -UNDEBUG

# C++ flags
CXXFLAGS := -DGS_ENABLE_OPENIPC -DGS_ENABLE_SPECTRUM=1 -DGS_ENABLE_ANALOG=1 -DGS_ENABLE_AVATAR=1 -std=c++17 `sdl2-config --cflags` -ffast-math -funroll-loops -Wall $(INCLUDE)
ifdef DEBUG
CXXFLAGS += $(DEBUG_FLAGS)
else
CXXFLAGS += -O3 -DNDEBUG
endif
CXXFLAGS += -DIMGUI_IMPL_OPENGL_ES2
# Without it recordings end at 2 GB on 32-bit systems. gs/radio/CMakeLists.txt has the same for its part.
CXXFLAGS += -D_FILE_OFFSET_BITS=64
ifeq ($(DCT_CALIBRATION),1)
CXXFLAGS += -DGS_ENABLE_DCT_CALIBRATION
endif
# 32-bit ARM: Debian and Raspbian compilers target CPUs without NEON by default, and then the
# video postprocessing is too slow for 1280x720. Every board with an ARMv7 CPU (Raspberry Pi 2
# and newer) has NEON; an armv6l one (Pi 1, Zero, Zero W) does not. With -O3 -ffast-math the
# compiler uses it for the plain loops as well. gs/radio/CMakeLists.txt has the same for its part.
ifeq ($(shell uname -m),armv7l)
CXXFLAGS += -march=armv7-a -mfpu=neon-vfpv4
# GCC 10.2 for 32-bit ARM let a pointer advance by itself: "vld1.16 {d16-d17}, [r8], r8" in
# AnalogDecoder::finishColour(). The GS crashed at the first analog picture in colour. This turns
# off the pass that combines a load with the step of its pointer.
CXXFLAGS += -fno-auto-inc-dec
endif
CFLAGS = $(CXXFLAGS)

#CPPFLAGS := -g -Wall -DRASPBERRY_PI $(INCLUDE)

# linker flags
#LDFLAGS := -L/usr/lib -L=/opt/vc/lib -lstdc++ -lm -lpthread -lz -lrt -lfreetype -lmmal_core -lmmal_util -lmmal_vc_client -lvcos -lbcm_host -lbrcmGLESv2 -lbrcmEGL -lts
#LDFLAGS := -L/usr/lib -L=/opt/vc/lib -lstdc++ -lm -lpthread -lz -lrt -lfreetype -lSDL2 -lGLESv2 -lturbojpeg -lmmal_core -lmmal_util -lmmal_vc_client -lvcos -lepoxy
LDFLAGS := -L/usr/lib/aarch64-linux-gnu/ -L/usr/lib/ -L/opt/vc/lib/ 
LDLIBS := -lstdc++ -lm -lpthread -lz -lrt -lfreetype -lSDL2 -lGLESv2 -ldrm -lstdc++fs -ldl

# GCC implements 64-bit atomics through libatomic on 32-bit ARM targets.
ifneq ($(filter armv6l armv7l,$(shell uname -m)),)
LDLIBS += -latomic
endif

# flags required for dependency generation; passed to compilers
DEPFLAGS = -MT $@ -MD -MP -MF $(DEPDIR)/$*.Td

# compile C source files
COMPILE.c = $(CC) $(DEPFLAGS) $(CFLAGS)  -c -o $@
# compile C++ source files
COMPILE.cc = $(CXX) $(DEPFLAGS) $(CXXFLAGS)  -c -o $@
# link object files to binary

LINK.o = $(LD) $(LDFLAGS) $(LDLIBS) -o $@


# precompile step
PRECOMPILE =
# postcompile step
POSTCOMPILE = mv -f $(DEPDIR)/$*.Td $(DEPDIR)/$*.d

all: $(BIN)

dist: $(DISTFILES)
	$(TAR) -cvzf $(DISTOUTPUT) $^

.PHONY: clean
clean:
	$(RM) -r $(RADIO_DIR) $(OBJDIR) $(DEPDIR) $(LJT_BUILD_DIR)

.PHONY: distclean
distclean: clean
	$(RM) $(BIN) $(DISTOUTPUT)

.PHONY: install
install:
	@echo no install tasks configured

.PHONY: uninstall
uninstall:
	@echo no uninstall tasks configured

.PHONY: check
check:
	@echo no tests configured

.PHONY: help
help:
	@echo available targets: all dist clean distclean install uninstall check debug

debug: CXXFLAGS += $(DEBUG_FLAGS)
debug: CFLAGS += $(DEBUG_FLAGS)
debug: all

# Rockchip MPP (hardware H.265/H.264 decoder) and RGA (NV12 -> RGB) are used for OpenIPC
# video when both development packages are installed (Radxa: librockchip-mpp-dev,
# librga-dev). A Radxa ZERO 3 decodes 1080p H.265 in software at only ~11 fps. The encoder for Analog recordings needs MPP only.
ROCKCHIP_MPP_LIBS := $(shell pkg-config --exists rockchip_mpp 2>/dev/null && pkg-config --libs rockchip_mpp)
ROCKCHIP_RGA_LIBS := $(if $(ROCKCHIP_MPP_LIBS),$(shell pkg-config --exists librga 2>/dev/null && pkg-config --libs librga))

# Keep the C++20 Devourer and PixelPilot dependencies local to the radio backend.
RADIO_DIR := build/usb
RADIO_LIBS := $(RADIO_DIR)/libgs_radio.a $(RADIO_DIR)/libopenipc_pixelpilot.a $(RADIO_DIR)/devourer/libdevourer.a
.PHONY: radio
radio:
	cmake -G Ninja -S radio -B $(RADIO_DIR) -DCMAKE_BUILD_TYPE=Release -DGS_ROCKCHIP_ENCODER=$(if $(ROCKCHIP_MPP_LIBS),ON,OFF) -DGS_ROCKCHIP_MPP=$(if $(ROCKCHIP_RGA_LIBS),ON,OFF)
	cmake --build $(RADIO_DIR) --target gs_radio --parallel 8

# Refresh make's cached archive timestamps after Ninja updates them in place.
$(RADIO_LIBS): radio
	@test -f $@
$(BIN): $(OBJS) $(LJT_LIB) $(RADIO_LIBS)
	$(LINK.o) $^ $(LDLIBS) -lusb-1.0 -lsodium -lavcodec -lavutil -lswscale $(ROCKCHIP_MPP_LIBS) $(ROCKCHIP_RGA_LIBS)

# Cortex-A55 instruction scheduling for the CPU deblocker on 64-bit ARM: the Radxa ZERO 3's
# in-order cores run its NEON loops ~20% faster with it (25 -> 20 ms per 1280x720 frame).
ifeq ($(shell uname -m),aarch64)
$(OBJDIR)/../components_gs/shared/gs_jpeg_cpu_deblock.o: CXXFLAGS += -mtune=cortex-a55
endif

# The analog decoder was tuned and tested without -ffast-math.
$(OBJDIR)/../components_gs/shared/gs_analog_decoder.o: CXXFLAGS += -fno-fast-math

# Other compiler flags need other objects: without this an old build keeps the ones it has.
$(OBJS): Makefile

# The generated jconfig.h must exist before any GS source including jpeglib.h compiles.
$(OBJS): | $(LJT_LIB)

$(LJT_LIB):
	cmake -S $(LJT_SOURCE_DIR) -B $(LJT_BUILD_DIR) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(LJT_BUILD_DIR) --parallel


$(OBJDIR)/%.o: %.c
$(OBJDIR)/%.o: %.c $(DEPDIR)/%.d
	$(PRECOMPILE)
	$(COMPILE.c) $<
	$(POSTCOMPILE)

$(OBJDIR)/%.o: %.cpp
$(OBJDIR)/%.o: %.cpp $(DEPDIR)/%.d
	$(PRECOMPILE)
	$(COMPILE.cc) $<
	$(POSTCOMPILE)

$(OBJDIR)/%.o: %.cc
$(OBJDIR)/%.o: %.cc $(DEPDIR)/%.d
	$(PRECOMPILE)
	$(COMPILE.cc) $<
	$(POSTCOMPILE)

$(OBJDIR)/%.o: %.cxx
$(OBJDIR)/%.o: %.cxx $(DEPDIR)/%.d
	$(PRECOMPILE)
	$(COMPILE.cc) $<
	$(POSTCOMPILE)

.PRECIOUS = $(DEPDIR)/%.d
$(DEPDIR)/%.d: ;

-include $(DEPS)
