#include "test_framework.h"

#include <cmath>

#include "gs_video_layout_shared.h"

using gs::render::ScreenTextureMap;
using gs::render::buildScreenTextureMap;

namespace
{

constexpr float kScreenWidth = 1280.0f;
constexpr float kScreenHeight = 720.0f;
constexpr int kStretch = 0;
constexpr int kLetterbox = 1;
constexpr int kCrop = 2;

//===================================================================================
//===================================================================================
// What a screen position shows: x and y run 0..1 from the top left corner.
struct Shown
{
    bool visible = false;
    float u = 0.0f;
    float v = 0.0f;
};

//===================================================================================
//===================================================================================
// Samples a map like the compositor does.
Shown sample(const ScreenTextureMap& map, float x, float y)
{
    Shown shown;
    shown.u = map.scale_u * x + map.offset_u;
    shown.v = map.scale_v * (1.0f - y) + map.offset_v;
    shown.visible = shown.u >= map.rect_x && shown.u <= map.rect_x + map.rect_width &&
                    shown.v >= map.rect_y && shown.v <= map.rect_y + map.rect_height;
    return shown;
}

//===================================================================================
//===================================================================================
// Compares texture coordinates.
bool near(float a, float b)
{
    return std::fabs(a - b) < 0.0005f;
}

//===================================================================================
//===================================================================================
// Builds a map for a picture without padding rows.
ScreenTextureMap mapFor(int width, int height, int mode, float zoom = 1.0f, bool rotated = false)
{
    return buildScreenTextureMap(kScreenWidth, kScreenHeight, width, height, width, height, mode, zoom, rotated);
}

}

TEST(ScreenTextureMap, SameAspectFillsScreenUpright)
{
    const ScreenTextureMap map = mapFor(1280, 720, kLetterbox);
    const Shown top_left = sample(map, 0.001f, 0.001f);
    CHECK(top_left.visible && near(top_left.u, 0.001f) && near(top_left.v, 0.001f));
    const Shown bottom_right = sample(map, 0.999f, 0.999f);
    CHECK(bottom_right.visible && near(bottom_right.u, 0.999f) && near(bottom_right.v, 0.999f));
}

TEST(ScreenTextureMap, LetterboxLeavesSideBars)
{
    // 4:3 on 16:9: bars of one eighth of the width.
    const ScreenTextureMap map = mapFor(960, 720, kLetterbox);
    CHECK(!sample(map, 0.12f, 0.5f).visible);
    CHECK(!sample(map, 0.88f, 0.5f).visible);
    const Shown left = sample(map, 0.126f, 0.5f);
    CHECK(left.visible && left.u < 0.01f && near(left.v, 0.5f));
}

TEST(ScreenTextureMap, StretchAndCropFillScreen)
{
    const Shown stretched = sample(mapFor(960, 720, kStretch), 0.25f, 0.25f);
    CHECK(stretched.visible && near(stretched.u, 0.25f) && near(stretched.v, 0.25f));
    // Crop: full width, a quarter of the height is cut (an eighth at the top).
    const Shown cropped = sample(mapFor(960, 720, kCrop), 0.001f, 0.001f);
    CHECK(cropped.visible && near(cropped.u, 0.001f) && std::fabs(cropped.v - 0.125f) < 0.002f);
}

TEST(ScreenTextureMap, ZoomKeepsCentre)
{
    for (const float zoom : {0.8f, 1.2f})
    {
        const Shown centre = sample(mapFor(1280, 720, kLetterbox, zoom), 0.5f, 0.5f);
        CHECK(centre.visible && near(centre.u, 0.5f) && near(centre.v, 0.5f));
    }
    CHECK(!sample(mapFor(1280, 720, kLetterbox, 0.8f), 0.09f, 0.5f).visible);
    CHECK(sample(mapFor(1280, 720, kLetterbox, 0.8f), 0.11f, 0.5f).visible);
    const Shown corner = sample(mapFor(1280, 720, kLetterbox, 1.25f), 0.001f, 0.001f);
    CHECK(corner.visible && std::fabs(corner.u - 0.1f) < 0.002f && std::fabs(corner.v - 0.1f) < 0.002f);
}

TEST(ScreenTextureMap, PaddingRowsAreNeverShown)
{
    for (const bool rotated : {false, true})
    {
        const ScreenTextureMap map =
            buildScreenTextureMap(kScreenWidth, kScreenHeight, 1920, 1080, 1920, 1088, kLetterbox, 1.0f, rotated);
        const float last_row = 1080.0f / 1088.0f;
        CHECK(map.rect_y >= 0.0f && map.rect_y + map.rect_height <= last_row + 0.0001f);
        const Shown picture_bottom = sample(map, 0.5f, rotated ? 0.0001f : 0.9999f);
        CHECK(picture_bottom.visible && near(picture_bottom.v, last_row));
    }
}

TEST(ScreenTextureMap, ImageFlipTurnsPictureInPlace)
{
    struct Case
    {
        int width;
        int height;
        int mode;
        float zoom;
    };
    for (const Case& c : {Case{1280, 720, kLetterbox, 1.0f}, Case{960, 720, kLetterbox, 0.9f},
                          Case{960, 720, kCrop, 1.3f}, Case{800, 456, kLetterbox, 1.0f}})
    {
        const ScreenTextureMap upright = mapFor(c.width, c.height, c.mode, c.zoom);
        const ScreenTextureMap turned = mapFor(c.width, c.height, c.mode, c.zoom, true);
        for (const float x : {0.05f, 0.3f, 0.77f})
        {
            for (const float y : {0.02f, 0.4f, 0.9f})
            {
                const Shown a = sample(upright, x, y);
                const Shown b = sample(turned, 1.0f - x, 1.0f - y);
                CHECK(a.visible == b.visible && near(a.u, b.u) && near(a.v, b.v));
            }
        }
    }
}

TEST(ScreenTextureMap, UnknownSizeIsHarmless)
{
    const ScreenTextureMap map = mapFor(0, 0, kLetterbox);
    CHECK(map.rect_width == 1.0f && map.rect_height == 1.0f);
}
