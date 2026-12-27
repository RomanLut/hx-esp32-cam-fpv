#include "test_framework.h"

#include "core/transport_kind.h"

using gs::core::TransportKind;

TEST(TransportKind, PersistedIdsRoundTrip)
{
    // The ids are stored in gs.ini: each kind keeps its number.
    const TransportKind kinds[] = {TransportKind::RawBroadcast, TransportKind::APFPV, TransportKind::TestTransport,
                                   TransportKind::WifiChannelScan, TransportKind::OpenIpcWfb, TransportKind::OpenIpcApfpv,
                                   TransportKind::Spectrum, TransportKind::Analog, TransportKind::Avatar};
    for (int id = 0; id < static_cast<int>(TransportKind::Count); id++)
    {
        CHECK_EQ(gs::core::transportKindToInt(kinds[id]), id);
        CHECK(gs::core::transportKindFromInt(id, TransportKind::TestTransport) == kinds[id]);
    }
}

TEST(TransportKind, UnknownIdFallsBack)
{
    CHECK(gs::core::transportKindFromInt(-1, TransportKind::RawBroadcast) == TransportKind::RawBroadcast);
    CHECK(gs::core::transportKindFromInt(static_cast<int>(TransportKind::Count), TransportKind::APFPV) == TransportKind::APFPV);
    CHECK_EQ(gs::core::transportKindToInt(TransportKind::Count), 0);
}

TEST(TransportKind, OpenIpcKinds)
{
    CHECK(gs::core::isOpenIpcTransportKind(TransportKind::OpenIpcWfb));
    CHECK(gs::core::isOpenIpcTransportKind(TransportKind::OpenIpcApfpv));
    CHECK(!gs::core::isOpenIpcTransportKind(TransportKind::RawBroadcast));
    CHECK(!gs::core::isOpenIpcTransportKind(TransportKind::APFPV));
    CHECK(!gs::core::isOpenIpcTransportKind(TransportKind::TestTransport));
    CHECK(!gs::core::isOpenIpcTransportKind(TransportKind::WifiChannelScan));
    CHECK(!gs::core::isOpenIpcTransportKind(TransportKind::Spectrum));
}

TEST(TransportKind, MeasurementKinds)
{
    CHECK(gs::core::isMeasurementTransportKind(TransportKind::WifiChannelScan));
    CHECK(gs::core::isMeasurementTransportKind(TransportKind::Spectrum));
    CHECK(!gs::core::isMeasurementTransportKind(TransportKind::RawBroadcast));
    CHECK(!gs::core::isMeasurementTransportKind(TransportKind::OpenIpcWfb));
    // It shows video: the overlays stay.
    CHECK(!gs::core::isMeasurementTransportKind(TransportKind::Analog));
    CHECK(!gs::core::isMeasurementTransportKind(TransportKind::Avatar));
}

TEST(TransportKind, KindsWithAnAdapterOfTheirOwn)
{
    CHECK(gs::core::usesOwnAdapterTransport(TransportKind::WifiChannelScan));
    CHECK(gs::core::usesOwnAdapterTransport(TransportKind::Spectrum));
    CHECK(gs::core::usesOwnAdapterTransport(TransportKind::Analog));
    CHECK(gs::core::usesOwnAdapterTransport(TransportKind::Avatar));
    CHECK(!gs::core::usesOwnAdapterTransport(TransportKind::RawBroadcast));
    CHECK(!gs::core::usesOwnAdapterTransport(TransportKind::OpenIpcApfpv));
}
