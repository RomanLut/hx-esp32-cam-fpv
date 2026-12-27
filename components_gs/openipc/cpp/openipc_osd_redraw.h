#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "packets.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Repairs the MSP OSD when a part of its stream was not received: a Walksnail Avatar VTX loses about a quarter of it when
// it has to repeat its blocks, see gs::avatar::MessageReader::on_empty.
//
// INAV sends what changed, and once a second it clears the screen and writes everything again, in the order of the
// screen. Only the changes have spaces in them: a redraw leaves them out. So a lost part has three effects, and without
// a gap nothing is done:
// - Texts of a redraw are missing, and would vanish for a second. A cell that may have been in the missing part keeps
//   what it showed before: between the texts before and after the gap, or all cells that were not written if the texts
//   do not come in the order of the screen. As a text can really be gone, that does not go on for ever.
// - The command to clear the screen is missing, and the old texts would stay below the new ones. It is noticed by texts
//   that are written again although they did not change.
// - A message is replaced by another one, of which only some words come. The rest of the old one must not stay beside
//   them, neither after a redraw nor after a change. A letter that both have at the same place is not sent with a
//   change, so it may be missing until the next redraw. That is better than a mixture that nobody can read.
class OsdRedraw
{
public:
    // To be called with the screen as it is before the command clears it.
    void cleared(OSDBuffer& screen)
    {
        end(screen);
        m_redraw = true;
    }

    // Something of the stream is missing here.
    void gap()
    {
        m_gap = true;
        m_had_gap = true;
    }

    void wrote(size_t row, size_t column, size_t length)
    {
        if (row >= OSD_ROWS || column >= OSD_COLS || length == 0)
        {
            return;
        }
        const size_t begin = row * OSD_COLS + column;
        const size_t end = begin + std::min<size_t>(length, OSD_COLS - column);
        m_texts.push_back({begin, end});
        for (size_t cell = begin; cell < end; cell++)
        {
            m_written.set(cell);
            m_kept[cell] = 0;
        }
        m_ordered = m_ordered && begin >= m_next;
        if (m_gap)
        {
            miss(m_next, begin);
            m_after_gap = begin;
            m_gap = false;
        }
        m_next = std::max(m_next, end);
    }

    // The screen is complete, or the next one begins.
    void end(OSDBuffer& screen)
    {
        if (m_had_gap)
        {
            repair(screen);
        }
        m_shown = screen;
        m_redraw = false;
        m_gap = false;
        m_had_gap = false;
        m_ordered = true;
        m_next = 0;
        m_after_gap = 0;
        m_texts.clear();
        m_written.reset();
        m_missed.reset();
    }

private:
    static constexpr size_t kCells = OSD_ROWS * OSD_COLS;
    // The VTX loses every fourth piece of the stream and sends nearly the same number of pieces a second, so the same text
    // can be in the gap many times in a row. A text that is really gone is removed by a change, or else by the first
    // redraw that has no gap there.
    static constexpr uint8_t kMostKept = 30;

    // From the first cell to the one behind the last.
    struct Text
    {
        size_t begin;
        size_t end;
    };

    static uint8_t maskOf(size_t cell) { return static_cast<uint8_t>(1U << (cell % OSD_COLS & 7)); }
    static uint8_t& lowOf(OSDBuffer& screen, size_t cell) { return screen.screenLow[cell / OSD_COLS][cell % OSD_COLS]; }
    static uint8_t& highOf(OSDBuffer& screen, size_t cell) { return screen.screenHigh[cell / OSD_COLS][cell % OSD_COLS >> 3]; }
    static bool isHigh(OSDBuffer& screen, size_t cell) { return (highOf(screen, cell) & maskOf(cell)) != 0; }

    static bool isEmpty(OSDBuffer& screen, size_t cell)
    {
        return !isHigh(screen, cell) && (lowOf(screen, cell) == 0 || lowOf(screen, cell) == ' ');
    }
    static bool isLetter(OSDBuffer& screen, size_t cell)
    {
        return !isHigh(screen, cell) && lowOf(screen, cell) >= 'A' && lowOf(screen, cell) <= 'Z';
    }
    static bool isSame(OSDBuffer& a, OSDBuffer& b, size_t cell)
    {
        return (isEmpty(a, cell) && isEmpty(b, cell)) || (lowOf(a, cell) == lowOf(b, cell) && isHigh(a, cell) == isHigh(b, cell));
    }
    static void copyCell(OSDBuffer& from, OSDBuffer& to, size_t cell)
    {
        lowOf(to, cell) = lowOf(from, cell);
        uint8_t& high = highOf(to, cell);
        high = static_cast<uint8_t>((high & ~maskOf(cell)) | (highOf(from, cell) & maskOf(cell)));
    }

    void miss(size_t begin, size_t end)
    {
        for (size_t cell = begin; cell < end; cell++)
        {
            m_missed.set(cell);
        }
    }

    // Whether everything is written again. Among changes there are hardly any texts that stay the same, but one that
    // INAV sends every time may come often when the ends of some screens were lost.
    bool isRewritten(OSDBuffer& screen)
    {
        constexpr size_t kEnough = 3;
        std::bitset<OSD_ROWS> rows;
        for (const Text& text : m_texts)
        {
            bool same = true;
            for (size_t cell = text.begin; cell < text.end && same; cell++)
            {
                same = !isEmpty(screen, cell) && isSame(screen, m_shown, cell);
            }
            if (same)
            {
                rows.set(text.begin / OSD_COLS);
            }
        }
        return rows.count() >= kEnough;
    }

    // When the end of a redraw is lost, the command that shows it is lost too, and the texts of the next change seem to
    // belong to it. Then nearly all of what the screen showed behind the gap was not written again.
    bool isWholeAfterGap()
    {
        size_t shown = 0;
        size_t written = 0;
        for (size_t cell = m_after_gap; cell < kCells; cell++)
        {
            const bool there = !isEmpty(m_shown, cell);
            shown += there ? 1 : 0;
            written += there && m_written.test(cell) ? 1 : 0;
        }
        return written * 2 >= shown;
    }

    // Marks the cells of messages that were replaced: words of the old screen with single spaces between them, of which
    // a letter is another one now, is gone, or a new one is there. Numbers and symbols change all the time.
    std::bitset<kCells> replaced(OSDBuffer& screen, bool redraw)
    {
        std::bitset<kCells> cells;
        for (size_t row = 0; row < OSD_ROWS; row++)
        {
            const size_t row_begin = row * OSD_COLS;
            const size_t row_end = row_begin + OSD_COLS;
            for (size_t begin = row_begin; begin < row_end;)
            {
                if (isEmpty(m_shown, begin))
                {
                    begin++;
                    continue;
                }
                size_t end = begin + 1;
                while (end < row_end && (!isEmpty(m_shown, end) || (end + 1 < row_end && !isEmpty(m_shown, end + 1))))
                {
                    end++;
                }
                // A word beside it belongs to it too.
                constexpr size_t kBeside = 4;
                bool other = false;
                for (size_t cell = std::max(begin, row_begin + kBeside) - kBeside; cell < std::min(end + kBeside, row_end); cell++)
                {
                    const bool gone = redraw && !m_written.test(cell) && !m_missed.test(cell) && isLetter(m_shown, cell);
                    const bool changed = m_written.test(cell) && !isSame(screen, m_shown, cell) && (isLetter(screen, cell) || isLetter(m_shown, cell));
                    other = other || gone || changed;
                }
                for (size_t cell = begin; cell < end && other; cell++)
                {
                    cells.set(cell);
                }
                begin = end;
            }
        }
        return cells;
    }

    void repair(OSDBuffer& screen)
    {
        if (m_gap)
        {
            miss(m_next, kCells);
        }
        if (!m_ordered || !isWholeAfterGap())
        {
            miss(0, kCells);
        }
        const bool redraw = m_redraw || isRewritten(screen);
        const std::bitset<kCells> old = replaced(screen, redraw);
        OSDBuffer empty = {};
        for (size_t cell = 0; cell < kCells; cell++)
        {
            if (m_written.test(cell))
            {
                continue;
            }
            const bool missed = m_missed.test(cell);
            if (old.test(cell))
            {
                copyCell(empty, screen, cell);
            }
            else if (redraw)
            {
                const bool keep = missed && m_kept[cell] < kMostKept;
                m_kept[cell] = keep ? static_cast<uint8_t>(m_kept[cell] + 1) : 0;
                copyCell(keep ? m_shown : empty, screen, cell);
            }
        }
    }

    // As it was before the texts since the last end().
    OSDBuffer m_shown = {};
    bool m_redraw = false;
    // Behind the last text, and anywhere.
    bool m_gap = false;
    bool m_had_gap = false;
    bool m_ordered = true;
    // Behind the last text.
    size_t m_next = 0;
    // The first text behind the last gap.
    size_t m_after_gap = 0;
    std::vector<Text> m_texts;
    std::bitset<kCells> m_written;
    std::bitset<kCells> m_missed;
    // For how many redraws a cell was kept.
    std::array<uint8_t, kCells> m_kept = {};
};

} // namespace gs::openipc
