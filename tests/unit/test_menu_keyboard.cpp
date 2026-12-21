#include "test_framework.h"

#include <string>

#include "core/menu_keyboard.h"

using gs::menu::MenuKeyboard;

namespace
{

//===================================================================================
//===================================================================================
// Moves the selection to the key with label and presses it (the shortest way, as the
// device test does).
void typeKey(MenuKeyboard& keyboard, const std::string& label)
{
    for (int i = 0; i < MenuKeyboard::kKeys; i++)
    {
        if (keyboard.label(keyboard.column(), keyboard.row()) == label)
        {
            keyboard.press();
            return;
        }
        keyboard.next();
    }
    CHECK(false);
}

}

TEST(MenuKeyboard, WalksTheGridColumnByColumnAndWraps)
{
    MenuKeyboard keyboard;
    keyboard.reset("");
    CHECK_EQ(keyboard.label(0, 0), std::string("1"));
    keyboard.next();
    CHECK_EQ(keyboard.label(keyboard.column(), keyboard.row()), std::string("q"));
    keyboard.next();
    keyboard.next();
    CHECK_EQ(keyboard.label(keyboard.column(), keyboard.row()), std::string("z"));
    // Past the bottom of a column: the top of the next one.
    keyboard.next();
    CHECK_EQ(keyboard.column(), 1);
    CHECK_EQ(keyboard.row(), 0);
    // Above the top: the bottom of the previous one.
    keyboard.previous();
    CHECK_EQ(keyboard.column(), 0);
    CHECK_EQ(keyboard.row(), 3);
    // Around the ends.
    keyboard.reset("");
    keyboard.previous();
    CHECK_EQ(keyboard.column(), MenuKeyboard::kCommandColumn);
    CHECK_EQ(keyboard.label(keyboard.column(), keyboard.row()), std::string("OK"));
    keyboard.next();
    CHECK_EQ(keyboard.column(), 0);
    CHECK_EQ(keyboard.row(), 0);
}

TEST(MenuKeyboard, TypesShiftsDeletesAndSubmits)
{
    MenuKeyboard keyboard;
    keyboard.reset("");
    typeKey(keyboard, "1");
    typeKey(keyboard, "2");
    typeKey(keyboard, "a");
    typeKey(keyboard, "Aa");
    CHECK(keyboard.shifted());
    CHECK_EQ(keyboard.label(1, 1), std::string("W"));
    typeKey(keyboard, "W");
    typeKey(keyboard, "Aa");
    typeKey(keyboard, "Space");
    typeKey(keyboard, "@");
    CHECK_EQ(keyboard.text(), std::string("12aW @"));
    typeKey(keyboard, "Del");
    keyboard.backspace();
    CHECK_EQ(keyboard.text(), std::string("12aW"));
    keyboard.select(MenuKeyboard::kCommandColumn, 3);
    CHECK(keyboard.press() == MenuKeyboard::Result::Submit);
    CHECK_EQ(keyboard.text(), std::string("12aW"));
    keyboard.reset(std::string(100, 'x'));
    CHECK_EQ(keyboard.text().size(), MenuKeyboard::kMaxLength);
    keyboard.select(0, 0);
    keyboard.press();
    CHECK_EQ(keyboard.text().size(), MenuKeyboard::kMaxLength);
}

TEST(MenuKeyboard, EveryKeyHasAUniqueLabel)
{
    MenuKeyboard keyboard;
    keyboard.reset("");
    for (int shift = 0; shift < 2; shift++)
    {
        std::string seen;
        for (int column = 0; column < MenuKeyboard::kCommandColumn; column++)
        {
            for (int row = 0; row < MenuKeyboard::kRows; row++)
            {
                const char c = keyboard.character(column, row);
                CHECK(c > ' ');
                CHECK(seen.find(c) == std::string::npos);
                seen.push_back(c);
            }
        }
        keyboard.select(MenuKeyboard::kCommandColumn, 0);
        keyboard.press();
    }
}
