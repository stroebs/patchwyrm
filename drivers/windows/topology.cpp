// Topology filters: a plain wire between the wave filter and a "Speakers" or
// "Microphone" jack, which is what makes Windows create the two endpoints.
#include "driver.h"

namespace {

KSDATARANGE g_analog = {sizeof(KSDATARANGE), 0, 0, 0, STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
                        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG), STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)};
PKSDATARANGE g_ranges[] = {&g_analog};

#define TOPO_PIN(flow, category)                                                                              \
    {                                                                                                         \
        0, 0, 0, nullptr,                                                                                     \
        {                                                                                                     \
            0, nullptr, 0, nullptr, ARRAYSIZE(g_ranges), g_ranges, flow, KSPIN_COMMUNICATION_NONE, &category, \
                nullptr, {0}                                                                                  \
        }                                                                                                     \
    }

PCPIN_DESCRIPTOR g_renderPins[] = {TOPO_PIN(KSPIN_DATAFLOW_IN, KSCATEGORY_AUDIO),
                                   TOPO_PIN(KSPIN_DATAFLOW_OUT, KSNODETYPE_SPEAKER)};
PCPIN_DESCRIPTOR g_capturePins[] = {TOPO_PIN(KSPIN_DATAFLOW_IN, KSNODETYPE_MICROPHONE),
                                    TOPO_PIN(KSPIN_DATAFLOW_OUT, KSCATEGORY_AUDIO)};
PCCONNECTION_DESCRIPTOR g_connections[] = {{PCFILTER_NODE, TOPO_PIN_IN, PCFILTER_NODE, TOPO_PIN_OUT}};

PCFILTER_DESCRIPTOR g_renderFilter = {0, nullptr, sizeof(PCPIN_DESCRIPTOR), ARRAYSIZE(g_renderPins),
                                      g_renderPins, sizeof(PCNODE_DESCRIPTOR), 0, nullptr,
                                      ARRAYSIZE(g_connections), g_connections, 0, nullptr};
PCFILTER_DESCRIPTOR g_captureFilter = {0, nullptr, sizeof(PCPIN_DESCRIPTOR), ARRAYSIZE(g_capturePins),
                                       g_capturePins, sizeof(PCNODE_DESCRIPTOR), 0, nullptr,
                                       ARRAYSIZE(g_connections), g_connections, 0, nullptr};

class TopologyMiniport final : public IMiniportTopology, public WyrmObject {
public:
    explicit TopologyMiniport(bool capture) : m_capture(capture) {}

    STDMETHODIMP_(ULONG) AddRef() { return Ref(); }
    STDMETHODIMP_(ULONG) Release() { return Unref(); }
    STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID iid, PVOID* out)
    {
        if (!IsEqualGUIDAligned(iid, IID_IUnknown) && !IsEqualGUIDAligned(iid, IID_IMiniport) &&
            !IsEqualGUIDAligned(iid, IID_IMiniportTopology)) {
            *out = nullptr;
            return STATUS_INVALID_PARAMETER;
        }
        *out = static_cast<IMiniportTopology*>(this);
        AddRef();
        return STATUS_SUCCESS;
    }
    IMP_IMiniportTopology;

private:
    const bool m_capture;
};

STDMETHODIMP_(NTSTATUS) TopologyMiniport::Init(PUNKNOWN, PRESOURCELIST, PPORTTOPOLOGY)
{
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) TopologyMiniport::GetDescription(PPCFILTER_DESCRIPTOR* out)
{
    *out = m_capture ? &g_captureFilter : &g_renderFilter;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
TopologyMiniport::DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG)
{
    return STATUS_NOT_IMPLEMENTED; // PortCls' default is right for analog pins
}

} // namespace

NTSTATUS CreateTopologyMiniport(bool capture, PUNKNOWN* out)
{
    auto* m = new TopologyMiniport(capture);
    if (!m) return STATUS_INSUFFICIENT_RESOURCES;
    *out = static_cast<IMiniportTopology*>(m);
    return STATUS_SUCCESS;
}
