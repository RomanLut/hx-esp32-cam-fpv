#include "gs_turned_rows.h"
#include "test_framework.h"

#include <vector>

// Every width, as the last pixels are copied differently from the others. Nothing is written beside the row.
TEST(TurnedRows, LastPixelComesFirst)
{
    int wrong = 0;
    for (size_t width = 0; width <= 100; width++)
    {
        std::vector<uint8_t> from(3 * width);
        for (size_t n = 0; n < from.size(); n++)
        {
            from[n] = static_cast<uint8_t>(37 * n + 11);
        }
        std::vector<uint8_t> to(3 * width + 2, 99);
        gs::copyTurnedRow(from.data(), to.data() + 1, width);
        wrong += to.front() != 99 || to.back() != 99 ? 1 : 0;
        for (size_t x = 0; x < width; x++)
        {
            for (size_t c = 0; c < 3; c++)
            {
                wrong += to[1 + 3 * x + c] != from[3 * (width - 1 - x) + c] ? 1 : 0;
            }
        }
    }
    CHECK_EQ(wrong, 0);
}
