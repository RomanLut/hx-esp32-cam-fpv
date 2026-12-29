#pragma once

#include <optional>
#include <string_view>

//===================================================================================
//===================================================================================
// Chips whose baseband samples can be recorded: RTL8812BU and RTL8822BU have an RTL8822B, RTL8812EU and
// RTL8822EU an RTL8822E. Both have the same logic analyzer, but not the same registers for its input.
enum class RealtekIqChip
{
    Rtl8822B,
    Rtl8822E,
};

//===================================================================================
//===================================================================================
// Whether the samples of an adapter can be recorded, by its model in the menu: "RTL8822BU 2357:0138".
inline bool modelGivesSamples(std::string_view model)
{
    const std::string_view chip = model.substr(0, model.find(' '));
    return chip == "RTL8822BU" || chip == "RTL8812EU";
}

//===================================================================================
//===================================================================================
// The chip with a name as Devourer reports it, if its samples can be recorded.
inline std::optional<RealtekIqChip> realtekIqChipNamed(std::string_view name)
{
    if (name == "RTL8822B")
    {
        return RealtekIqChip::Rtl8822B;
    }
    if (name == "RTL8822E")
    {
        return RealtekIqChip::Rtl8822E;
    }
    return std::nullopt;
}
