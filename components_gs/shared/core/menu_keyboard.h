#pragma once

#include <cstddef>
#include <string>

namespace gs::menu
{

//===================================================================================
//===================================================================================
// On-screen keyboard for text entry with the menu keys only (the Oculus Go has no
// system keyboard for VrApi apps, and a headset may have only its volume buttons): a
// grid of 10 character columns and one column of Aa / Space / Del / OK. Next and
// previous walk the grid column by column (past the bottom of a column to the top of
// the next one, wrapping around the ends), so two keys reach every key.
class MenuKeyboard
{
public:
    static constexpr int kColumns = 11;
    static constexpr int kRows = 4;
    static constexpr int kKeys = kColumns * kRows;
    // The column of Aa / Space / Del / OK.
    static constexpr int kCommandColumn = kColumns - 1;
    static constexpr size_t kMaxLength = 64;

    //===================================================================================
    //===================================================================================
    // What a key press did.
    enum class Result
    {
        Typed,
        // OK: the text is complete.
        Submit,
    };

    // Starts over with text, the selection on the first key, lowercase.
    void reset(const std::string& text);
    // The next / previous key in column order.
    void next();
    void previous();
    // Presses the selected key: types its character, toggles Aa, adds a space, deletes
    // the last character, or reports OK.
    Result press();
    void backspace();

    const std::string& text() const
    {
        return m_text;
    }
    int column() const
    {
        return m_index / kRows;
    }
    int row() const
    {
        return m_index % kRows;
    }
    bool shifted() const
    {
        return m_shifted;
    }
    // Moves the selection to a key (a click on it).
    void select(int column, int row);
    // Label of a key with the current shift state ("q", "Q", "Aa", "Space", "Del", "OK").
    std::string label(int column, int row) const;
    // Character a character key types, 0 for the command column.
    char character(int column, int row) const;

private:
    std::string m_text;
    // Selected key: column * kRows + row.
    int m_index = 0;
    bool m_shifted = false;
};

}
