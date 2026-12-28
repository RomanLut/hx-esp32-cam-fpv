#include "gs_vr_canvas.h"
#include "test_framework.h"

#include <algorithm>
#include <cmath>

using gs::render::VrCanvas;

// Every column of the screen shows the column of the picture that the GPU path draws there, and black where that draws
// nothing.
TEST(VrCanvas, ShowsTheSameAsTheGpu)
{
    constexpr int kScreenHeight = 720;
    for (const int screen_width : {1280, 800})
    {
        for (const ScreenAspectRatio aspect : {ScreenAspectRatio::LETTERBOX, ScreenAspectRatio::STRETCH, ScreenAspectRatio::ASPECT16X9})
        {
            for (const auto& [frame_width, frame_height, video_aspect] : {std::tuple{768, 576, 4.0f / 3.0f}, std::tuple{768, 576, 16.0f / 9.0f},
                                                                          std::tuple{1280, 720, 16.0f / 9.0f}, std::tuple{320, 240, 4.0f / 3.0f}})
            {
                for (const float zoom : {0.5f, 0.9f, 1.0f, 1.5f})
                {
                    for (const float separation : {-0.3f, -0.05f, 0.0f, 0.1f, 0.3f})
                    {
                        const VrCanvas canvas = gs::render::buildVrCanvas(screen_width, kScreenHeight, aspect, zoom, separation, frame_width, frame_height, video_aspect);
                        REQUIRE(canvas.width > 0);
                        CHECK_EQ(canvas.width % 2 + canvas.eye_width % 2 + canvas.eye_x[1] % 2 + canvas.frame_x[0] % 2 + canvas.frame_x[1] % 2, 0);
                        CHECK(canvas.eye_x[0] == 0 && canvas.eye_x[1] >= canvas.eye_width);
                        CHECK(canvas.frame_x[0] >= 0 && canvas.frame_x[1] >= 0 && canvas.eye_width + std::max(canvas.frame_x[0], canvas.frame_x[1]) <= frame_width);
                        CHECK(canvas.screen_x >= 0 && canvas.screen_x + canvas.screen_width <= screen_width);

                        const int half = screen_width / 2;
                        const int offset = static_cast<int>(std::lround(separation * half));
                        int wrong = 0;
                        for (int x = 0; x < screen_width; x++)
                        {
                            const int eye = x < half ? 0 : 1;
                            const gs::render::RectI rect = gs::render::buildLetterboxedRect(eye == 0 ? offset : half - offset, 0, half, kScreenHeight, video_aspect, aspect);
                            const float width = static_cast<float>(rect.x2 - rect.x1) * zoom;
                            const float left = static_cast<float>(rect.x1 + rect.x2) * 0.5f - width * 0.5f;
                            const float scale = static_cast<float>(frame_width) / width;
                            const float wanted = (static_cast<float>(x) + 0.5f - left) * scale;
                            const float in_canvas = (static_cast<float>(x - canvas.screen_x) + 0.5f) * static_cast<float>(canvas.width) / static_cast<float>(canvas.screen_width);
                            const float found = in_canvas - static_cast<float>(canvas.eye_x[eye]) + static_cast<float>(canvas.frame_x[eye]);
                            const bool shown = in_canvas >= static_cast<float>(canvas.eye_x[eye]) && in_canvas < static_cast<float>(canvas.eye_x[eye] + canvas.eye_width);
                            const bool inside = wanted > 2.0f + scale && wanted < static_cast<float>(frame_width) - 2.0f - scale;
                            const bool outside = wanted < -2.0f - scale || wanted > static_cast<float>(frame_width) + 2.0f + scale;
                            // At the cuts of the screen too: one column of it, and the even positions.
                            const bool at_cut = x < 2 || x >= screen_width - 2 || std::abs(x - half) < 2;
                            wrong += (inside && !at_cut && !shown) || (outside && shown) || (inside && shown && std::abs(wanted - found) > 2.0f + scale) ? 1 : 0;
                        }
                        CHECK_EQ(wrong, 0);
                    }
                }
            }
        }
    }
}

// The rows, and settings that leave nothing.
TEST(VrCanvas, RowsAndNothing)
{
    const VrCanvas canvas = gs::render::buildVrCanvas(1280, 720, ScreenAspectRatio::LETTERBOX, 1.0f, 0.0f, 768, 576, 4.0f / 3.0f);
    CHECK_EQ(canvas.width, 1536);
    CHECK_EQ(canvas.eye_x[1], 768);
    CHECK(canvas.top == 120.0f && canvas.height == 480.0f);
    CHECK_EQ(gs::render::buildVrCanvas(1280, 720, ScreenAspectRatio::LETTERBOX, 1.0f, 0.0f, 0, 0, 1.0f).width, 0);
    CHECK_EQ(gs::render::buildVrCanvas(1280, 720, ScreenAspectRatio::LETTERBOX, 0.5f, -2.0f, 768, 576, 4.0f / 3.0f).width, 0);
}
