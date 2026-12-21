#include "menu_keyboard.h"

namespace gs::menu
{

namespace
{

// Character rows, lowercase and shifted (10 characters each).
const char* const kLower[MenuKeyboard::kRows] = {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm._@"};
const char* const kUpper[MenuKeyboard::kRows] = {"!#$%&*()+=", "QWERTYUIOP", "ASDFGHJKL_", "ZXCVBNM,:/"};
const char* const kCommands[MenuKeyboard::kRows] = {"Aa", "Space", "Del", "OK"};

}

//===================================================================================
//===================================================================================
// Starts over with text, the selection on the first key, lowercase.
void MenuKeyboard::reset(const std::string& text)
{
    m_text = text.substr(0, kMaxLength);
    m_index = 0;
    m_shifted = false;
}

//===================================================================================
//===================================================================================
// The next key down the column, then the top of the next column.
void MenuKeyboard::next()
{
    m_index = (m_index + 1) % kKeys;
}

//===================================================================================
//===================================================================================
// The previous key up the column, then the bottom of the previous column.
void MenuKeyboard::previous()
{
    m_index = (m_index + kKeys - 1) % kKeys;
}

//===================================================================================
//===================================================================================
// Moves the selection to a key.
void MenuKeyboard::select(int column, int row)
{
    if (column >= 0 && column < kColumns && row >= 0 && row < kRows)
    {
        m_index = column * kRows + row;
    }
}

//===================================================================================
//===================================================================================
// Presses the selected key.
MenuKeyboard::Result MenuKeyboard::press()
{
    if (column() == kCommandColumn)
    {
        switch (row())
        {
            case 0: m_shifted = !m_shifted; break;
            case 1:
                if (m_text.size() < kMaxLength)
                {
                    m_text.push_back(' ');
                }
                break;
            case 2: backspace(); break;
            default: return Result::Submit;
        }
        return Result::Typed;
    }
    if (m_text.size() < kMaxLength)
    {
        m_text.push_back(character(column(), row()));
    }
    return Result::Typed;
}

//===================================================================================
//===================================================================================
// Deletes the last character.
void MenuKeyboard::backspace()
{
    if (!m_text.empty())
    {
        m_text.pop_back();
    }
}

//===================================================================================
//===================================================================================
// Character a character key types with the current shift state.
char MenuKeyboard::character(int column, int row) const
{
    if (column < 0 || column >= kCommandColumn || row < 0 || row >= kRows)
    {
        return 0;
    }
    return (m_shifted ? kUpper : kLower)[row][column];
}

//===================================================================================
//===================================================================================
// Label of a key with the current shift state.
std::string MenuKeyboard::label(int column, int row) const
{
    if (column == kCommandColumn && row >= 0 && row < kRows)
    {
        return kCommands[row];
    }
    const char c = character(column, row);
    return c != 0 ? std::string(1, c) : std::string();
}

}
