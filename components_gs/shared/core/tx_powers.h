#pragma once

namespace gs::core
{

//===================================================================================
//===================================================================================
// TX power of each USB adapter. It is a step of the adapter's chip and no unit: the same number is another output on
// another adapter, so each one has its own.
struct TxPowers
{
    int adapter1 = 45;
    int adapter2 = 45;

    // By the number in the menu ("Wifi Adapter 1"). A third adapter has no number (0) and gets that of the first.
    int& of(int number) { return number == 2 ? adapter2 : adapter1; }
    int of(int number) const { return number == 2 ? adapter2 : adapter1; }
};

}
