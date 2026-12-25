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
