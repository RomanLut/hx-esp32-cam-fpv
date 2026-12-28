#pragma once

#include <cstddef>
#include <cstdint>

#include "avatar_link.h"

// The first symbol of its block that is whole in each of the four pieces of a frame, see gs::avatar::kPieceStarts.
constexpr int kFirstSymbols[4] = {0, 0, 4, 4};
constexpr size_t kPieceWords = 8192;

//===================================================================================
//===================================================================================
// A piece in a file: first what the chip's program sends with it, see RealtekIqStream::ScheduleReport.
struct Piece
{
    uint32_t number;                                  // 4 times the frame plus the number in it
    uint32_t start;                                   // of the frame
    uint32_t steering;
    uint32_t sent;
    uint64_t words[kPieceWords];
};
static_assert(sizeof(Piece) == 16 + 8 * kPieceWords);
