// The USB ports the Linux GS takes its radios from, while cards are plugged in and out.

#include "test_framework.h"

#include "gs_linux_radio_slots.h"

namespace
{
using Ports = std::vector<std::string>;
}

//===================================================================================
//===================================================================================
// Started without a card: the first ones that come are used, once two checks saw them.
TEST(LinuxRadioSlots, StartsEmptyAndTakesCardsThatCome)
{
    LinuxRadioSlots slots;
    slots.select({}, true);
    CHECK(!slots.update({}));
    CHECK(!slots.update({{"1-1.3", 5}}));
    CHECK(!slots.isSettled({"1-1.3", 5}));
    CHECK(slots.update({{"1-1.3", 5}}));
    CHECK(slots.isSettled({"1-1.3", 5}));
    CHECK(slots.ports() == Ports({"1-1.3"}));

    slots.update({{"1-1.2", 6}, {"1-1.3", 5}});
    CHECK(slots.update({{"1-1.2", 6}, {"1-1.3", 5}}));
    // In the order of the ports, as after a start with both.
    CHECK(slots.ports() == Ports({"1-1.2", "1-1.3"}));
    CHECK_EQ(slots.slotOf("1-1.2"), 1u);
    CHECK_EQ(slots.slotOf("1-1.4"), 0u);
    // Two are enough.
    slots.update({{"1-1.2", 6}, {"1-1.3", 5}, {"1-1.4", 7}});
    CHECK(!slots.update({{"1-1.2", 6}, {"1-1.3", 5}, {"1-1.4", 7}}));
    CHECK_EQ(slots.ports().size(), 2u);
}

//===================================================================================
//===================================================================================
// Another card in the same socket has the same port, but must settle under its new address.
TEST(LinuxRadioSlots, SwapInTheSamePort)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.3"}, true);
    slots.update({{"1-1.3", 4}});
    slots.update({{"1-1.3", 4}});
    CHECK(slots.isSettled({"1-1.3", 4}));
    CHECK(!slots.update({}));
    CHECK(!slots.isSettled({"1-1.3", 4}));
    CHECK(!slots.update({{"1-1.3", 9}}));
    CHECK(!slots.isSettled({"1-1.3", 9}));
    CHECK(!slots.update({{"1-1.3", 9}}));
    CHECK(slots.isSettled({"1-1.3", 9}));
    CHECK(slots.ports() == Ports({"1-1.3"}));
}

//===================================================================================
//===================================================================================
// A card that moves to another port gets its number back, and the other card keeps its own.
TEST(LinuxRadioSlots, CardInAnotherPortFillsTheEmptySlot)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.1", "1-1.2"}, true);
    slots.update({{"1-1.1", 4}, {"1-1.2", 5}});
    slots.update({{"1-1.2", 5}});
    slots.update({{"1-1.2", 5}});
    CHECK(slots.ports() == Ports({"1-1.1", "1-1.2"}));
    slots.update({{"1-1.2", 5}, {"1-1.4", 6}});
    CHECK(slots.update({{"1-1.2", 5}, {"1-1.4", 6}}));
    CHECK(slots.ports() == Ports({"1-1.4", "1-1.2"}));
}

//===================================================================================
//===================================================================================
// A card that enumerates again is away for a moment. A third card must not take its slot then.
TEST(LinuxRadioSlots, ShortAbsenceKeepsTheSlot)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.1", "1-1.2"}, true);
    slots.update({{"1-1.1", 4}, {"1-1.2", 5}, {"1-1.3", 6}});
    slots.update({{"1-1.1", 4}, {"1-1.2", 5}, {"1-1.3", 6}});
    CHECK(!slots.update({{"1-1.2", 5}, {"1-1.3", 6}}));
    CHECK(!slots.update({{"1-1.1", 7}, {"1-1.2", 5}, {"1-1.3", 6}}));
    CHECK(slots.ports() == Ports({"1-1.1", "1-1.2"}));
    // Really gone: the third one replaces it.
    slots.update({{"1-1.2", 5}, {"1-1.3", 6}});
    CHECK(slots.update({{"1-1.2", 5}, {"1-1.3", 6}}));
    CHECK(slots.ports() == Ports({"1-1.3", "1-1.2"}));
}

//===================================================================================
//===================================================================================
// With radios named on the command line, only their ports are used.
TEST(LinuxRadioSlots, NamedPortsOnly)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.1"}, false);
    slots.update({{"1-1.2", 5}});
    CHECK(!slots.update({{"1-1.2", 5}}));
    CHECK(slots.ports() == Ports({"1-1.1"}));
}

// A slow card in the first port: the numbers are those of a start with both, not in the order they were found.
TEST(LinuxRadioSlots, LateCardGetsTheNumberOfItsPort)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.10"}, true);
    slots.update({{"1-1.10", 5}});
    CHECK_EQ(slots.slotOf("1-1.10"), 1u);
    slots.update({{"1-1.2", 6}, {"1-1.10", 5}});
    slots.update({{"1-1.2", 6}, {"1-1.10", 5}});
    CHECK_EQ(slots.slotOf("1-1.2"), 1u);
    CHECK_EQ(slots.slotOf("1-1.10"), 2u);
    // From now on they keep them.
    slots.update({{"1-1.10", 5}});
    CHECK_EQ(slots.slotOf("1-1.10"), 2u);
}
