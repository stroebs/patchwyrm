// WaveRT miniport and stream, used for both the render and the capture side.
// Clients read and write the cyclic buffer directly; cable.cpp moves the audio.
#include "driver.h"

namespace {

constexpr ULONG kMaxBufferFrames = WYRM_SAMPLE_RATE; // 1 s
constexpr ULONG kMinBufferFrames = 96;               // 2 ms

// ---- Filter description ----------------------------------------------------

#define PCM_RANGE(bits)                                                                              \
    {                                                                                                \
        {sizeof(KSDATARANGE_AUDIO), 0, 0, 0, STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),                  \
         STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM), STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)}, \
            WYRM_CHANNELS, bits, bits, WYRM_SAMPLE_RATE, WYRM_SAMPLE_RATE                            \
    }

KSDATARANGE_AUDIO g_pcm32 = PCM_RANGE(32);
KSDATARANGE_AUDIO g_pcm16 = PCM_RANGE(16);
PKSDATARANGE g_streamRanges[] = {reinterpret_cast<PKSDATARANGE>(&g_pcm32), reinterpret_cast<PKSDATARANGE>(&g_pcm16)};
KSDATARANGE g_analog = {sizeof(KSDATARANGE), 0, 0, 0, STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
                        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG), STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)};
PKSDATARANGE g_bridgeRanges[] = {&g_analog};

#define STREAM_PIN(flow)                                                                                 \
    {                                                                                                    \
        1, 1, 0, nullptr,                                                                                \
        {                                                                                                \
            0, nullptr, 0, nullptr, ARRAYSIZE(g_streamRanges), g_streamRanges, flow,                     \
                KSPIN_COMMUNICATION_SINK, &KSCATEGORY_AUDIO, nullptr, {0}                                \
        }                                                                                                \
    }
#define BRIDGE_PIN(flow)                                                                                 \
    {                                                                                                    \
        0, 0, 0, nullptr,                                                                                \
        {                                                                                                \
            0, nullptr, 0, nullptr, ARRAYSIZE(g_bridgeRanges), g_bridgeRanges, flow,                     \
                KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, nullptr, {0}                                \
        }                                                                                                \
    }

PCPIN_DESCRIPTOR g_renderPins[] = {STREAM_PIN(KSPIN_DATAFLOW_IN), BRIDGE_PIN(KSPIN_DATAFLOW_OUT)};
PCPIN_DESCRIPTOR g_capturePins[] = {STREAM_PIN(KSPIN_DATAFLOW_OUT), BRIDGE_PIN(KSPIN_DATAFLOW_IN)};
PCNODE_DESCRIPTOR g_renderNodes[] = {{0, nullptr, &KSNODETYPE_DAC, nullptr}};
PCNODE_DESCRIPTOR g_captureNodes[] = {{0, nullptr, &KSNODETYPE_ADC, nullptr}};
// A node's pin 1 is its input, pin 0 its output.
PCCONNECTION_DESCRIPTOR g_renderConnections[] = {{PCFILTER_NODE, WAVE_PIN_STREAM, 0, 1},
                                                 {0, 0, PCFILTER_NODE, WAVE_PIN_BRIDGE}};
PCCONNECTION_DESCRIPTOR g_captureConnections[] = {{PCFILTER_NODE, WAVE_PIN_BRIDGE, 0, 1},
                                                  {0, 0, PCFILTER_NODE, WAVE_PIN_STREAM}};

// Returns 16 or 32, or 0 when the format is not one we take.
ULONG FormatBits(const KSDATAFORMAT* format)
{
    if (format->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEX) ||
        !IsEqualGUIDAligned(format->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !IsEqualGUIDAligned(format->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX))
        return 0;
    const WAVEFORMATEX& w = reinterpret_cast<const KSDATAFORMAT_WAVEFORMATEX*>(format)->WaveFormatEx;
    if (w.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        constexpr ULONG extensible = sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE);
        if (format->FormatSize < extensible ||
            w.cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
            return 0;
        const auto& x = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(w);
        if (!IsEqualGUIDAligned(x.SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
            x.Samples.wValidBitsPerSample > w.wBitsPerSample)
            return 0;
    } else if (w.wFormatTag != WAVE_FORMAT_PCM) {
        return 0;
    }
    if (w.nChannels != WYRM_CHANNELS || w.nSamplesPerSec != WYRM_SAMPLE_RATE ||
        (w.wBitsPerSample != 16 && w.wBitsPerSample != 32) ||
        w.nBlockAlign != w.nChannels * w.wBitsPerSample / 8)
        return 0;
    return w.wBitsPerSample;
}

// No KSPROPERTY_PIN_PROPOSEDATAFORMAT handler: with one that turned down other
// formats, Windows marked both devices "not present". Without it, Windows goes
// by the data ranges above.
PCFILTER_DESCRIPTOR g_renderFilter = {0, nullptr, sizeof(PCPIN_DESCRIPTOR), ARRAYSIZE(g_renderPins),
                                      g_renderPins, sizeof(PCNODE_DESCRIPTOR), ARRAYSIZE(g_renderNodes),
                                      g_renderNodes, ARRAYSIZE(g_renderConnections), g_renderConnections,
                                      0, nullptr};
PCFILTER_DESCRIPTOR g_captureFilter = {0, nullptr, sizeof(PCPIN_DESCRIPTOR), ARRAYSIZE(g_capturePins),
                                       g_capturePins, sizeof(PCNODE_DESCRIPTOR), ARRAYSIZE(g_captureNodes),
                                       g_captureNodes, ARRAYSIZE(g_captureConnections), g_captureConnections,
                                       0, nullptr};

// ---- Stream ----------------------------------------------------------------

class WaveStream final : public IMiniportWaveRTStreamNotification, public WyrmObject {
public:
    // The caller has claimed the direction; the stream gives it back.
    WaveStream(bool capture, ULONG bits, PPORTWAVERTSTREAM port) : m_capture(capture), m_bits(bits), m_port(port)
    {
        m_port->AddRef();
    }

    STDMETHODIMP_(ULONG) AddRef() { return Ref(); }
    STDMETHODIMP_(ULONG) Release() { return Unref(); }
    STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID iid, PVOID* out)
    {
        if (!IsEqualGUIDAligned(iid, IID_IUnknown) && !IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStream) &&
            !IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStreamNotification)) {
            *out = nullptr;
            return STATUS_INVALID_PARAMETER;
        }
        *out = static_cast<IMiniportWaveRTStreamNotification*>(this);
        AddRef();
        return STATUS_SUCCESS;
    }
    IMP_IMiniportWaveRTStream;
    IMP_IMiniportWaveRTStreamNotification;

private:
    ~WaveStream() override
    {
        FreeBuffer();
        CableRelease(m_capture);
        m_port->Release();
    }
    void FreeBuffer();

    const bool m_capture;
    const ULONG m_bits;
    PPORTWAVERTSTREAM const m_port;
    PMDL m_mdl = nullptr;
    void* m_mapped = nullptr;
};

void WaveStream::FreeBuffer()
{
    CableSetBuffer(m_capture, nullptr, 0, m_bits, 0); // the engine lets go first
    if (m_mapped) m_port->UnmapAllocatedPages(m_mapped, m_mdl);
    if (m_mdl) m_port->FreePagesFromMdl(m_mdl);
    m_mapped = nullptr;
    m_mdl = nullptr;
}

STDMETHODIMP_(NTSTATUS)
WaveStream::AllocateBufferWithNotification(ULONG notifications, ULONG requested, PMDL* mdl, ULONG* actual,
                                           ULONG* offset, MEMORY_CACHING_TYPE* cache)
{
    if (m_mdl) return STATUS_ALREADY_COMMITTED;
    if (notifications > 2) return STATUS_INVALID_PARAMETER;
    const ULONG frameBytes = WYRM_CHANNELS * m_bits / 8;
    ULONG frames = requested / frameBytes;
    if (frames < kMinBufferFrames) frames = kMinBufferFrames;
    if (frames > kMaxBufferFrames) frames = kMaxBufferFrames;
    frames &= ~1u; // splits evenly into two halves
    const ULONG bytes = frames * frameBytes;

    PHYSICAL_ADDRESS highest;
    highest.QuadPart = MAXLONGLONG;
    PMDL pages = m_port->AllocatePagesForMdl(highest, bytes);
    if (!pages) return STATUS_INSUFFICIENT_RESOURCES;
    if (MmGetMdlByteCount(pages) < bytes) {
        m_port->FreePagesFromMdl(pages);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    void* mapped = m_port->MapAllocatedPages(pages, MmCached);
    if (!mapped) {
        m_port->FreePagesFromMdl(pages);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(mapped, MmGetMdlByteCount(pages)); // whole pages reach user mode

    m_mdl = pages;
    m_mapped = mapped;
    CableSetBuffer(m_capture, mapped, frames, m_bits, notifications);
    *mdl = pages;
    *actual = bytes;
    *offset = 0;
    *cache = MmCached;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID) WaveStream::FreeBufferWithNotification(PMDL, ULONG) { FreeBuffer(); }

STDMETHODIMP_(NTSTATUS)
WaveStream::AllocateAudioBuffer(ULONG requested, PMDL* mdl, ULONG* actual, ULONG* offset, MEMORY_CACHING_TYPE* cache)
{
    return AllocateBufferWithNotification(0, requested, mdl, actual, offset, cache);
}

STDMETHODIMP_(VOID) WaveStream::FreeAudioBuffer(PMDL, ULONG) { FreeBuffer(); }

STDMETHODIMP_(NTSTATUS) WaveStream::RegisterNotificationEvent(PKEVENT event) { return CableAddEvent(m_capture, event); }
STDMETHODIMP_(NTSTATUS) WaveStream::UnregisterNotificationEvent(PKEVENT event)
{
    return CableRemoveEvent(m_capture, event);
}

STDMETHODIMP_(NTSTATUS) WaveStream::SetFormat(PKSDATAFORMAT) { return STATUS_NOT_SUPPORTED; }

STDMETHODIMP_(NTSTATUS) WaveStream::SetState(KSSTATE state)
{
    CableSetRunning(m_capture, state == KSSTATE_RUN, state == KSSTATE_STOP);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) WaveStream::GetPosition(PKSAUDIO_POSITION position)
{
    const ULONGLONG bytes = static_cast<ULONGLONG>(CablePosition(m_capture)) * WYRM_CHANNELS * m_bits / 8;
    position->PlayOffset = bytes;
    position->WriteOffset = bytes;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID) WaveStream::GetHWLatency(KSRTAUDIO_HWLATENCY* latency) { RtlZeroMemory(latency, sizeof(*latency)); }
// No hardware registers to map: Windows falls back to GetPosition.
STDMETHODIMP_(NTSTATUS) WaveStream::GetPositionRegister(KSRTAUDIO_HWREGISTER*) { return STATUS_NOT_IMPLEMENTED; }
STDMETHODIMP_(NTSTATUS) WaveStream::GetClockRegister(KSRTAUDIO_HWREGISTER*) { return STATUS_NOT_IMPLEMENTED; }

// ---- Miniport --------------------------------------------------------------

class WaveMiniport final : public IMiniportWaveRT, public WyrmObject {
public:
    explicit WaveMiniport(bool capture) : m_capture(capture) {}

    STDMETHODIMP_(ULONG) AddRef() { return Ref(); }
    STDMETHODIMP_(ULONG) Release() { return Unref(); }
    STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID iid, PVOID* out)
    {
        if (!IsEqualGUIDAligned(iid, IID_IUnknown) && !IsEqualGUIDAligned(iid, IID_IMiniport) &&
            !IsEqualGUIDAligned(iid, IID_IMiniportWaveRT)) {
            *out = nullptr;
            return STATUS_INVALID_PARAMETER;
        }
        *out = static_cast<IMiniportWaveRT*>(this);
        AddRef();
        return STATUS_SUCCESS;
    }
    IMP_IMiniportWaveRT;

private:
    const bool m_capture;
};

STDMETHODIMP_(NTSTATUS) WaveMiniport::Init(PUNKNOWN, PRESOURCELIST, PPORTWAVERT) { return STATUS_SUCCESS; }

STDMETHODIMP_(NTSTATUS) WaveMiniport::GetDescription(PPCFILTER_DESCRIPTOR* out)
{
    *out = m_capture ? &g_captureFilter : &g_renderFilter;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
WaveMiniport::DataRangeIntersection(ULONG pin, PKSDATARANGE client, PKSDATARANGE own, ULONG size, PVOID out,
                                    PULONG outSize)
{
    if (pin != WAVE_PIN_STREAM) return STATUS_NOT_IMPLEMENTED; // PortCls does the analog side
    // PortCls would do this side too, but Windows then takes only 16 bit.
    const auto wants = [](const GUID& asked, const GUID& have) {
        return IsEqualGUIDAligned(asked, have) || IsEqualGUIDAligned(asked, KSDATAFORMAT_TYPE_WILDCARD);
    };
    if (client->FormatSize < sizeof(KSDATARANGE_AUDIO) || !wants(client->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !wants(client->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
        !wants(client->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX))
        return STATUS_NO_MATCH;
    const auto& c = reinterpret_cast<const KSDATARANGE_AUDIO&>(*client);
    const ULONG bits = reinterpret_cast<const KSDATARANGE_AUDIO*>(own)->MaximumBitsPerSample;
    if (c.MaximumChannels < WYRM_CHANNELS || c.MinimumBitsPerSample > bits || c.MaximumBitsPerSample < bits ||
        c.MinimumSampleFrequency > WYRM_SAMPLE_RATE || c.MaximumSampleFrequency < WYRM_SAMPLE_RATE)
        return STATUS_NO_MATCH;

    constexpr ULONG needed = sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE);
    *outSize = needed;
    if (size == 0 || !out) return STATUS_BUFFER_OVERFLOW;
    if (size < needed) return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(out, needed);
    auto& f = *static_cast<KSDATAFORMAT*>(out);
    auto& w = *reinterpret_cast<WAVEFORMATEXTENSIBLE*>(&f + 1);
    f.FormatSize = needed;
    f.SampleSize = WYRM_CHANNELS * bits / 8;
    f.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    f.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    f.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    w.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.Format.nChannels = WYRM_CHANNELS;
    w.Format.nSamplesPerSec = WYRM_SAMPLE_RATE;
    w.Format.wBitsPerSample = static_cast<WORD>(bits);
    w.Format.nBlockAlign = static_cast<WORD>(f.SampleSize);
    w.Format.nAvgBytesPerSec = WYRM_SAMPLE_RATE * f.SampleSize;
    w.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    w.Samples.wValidBitsPerSample = static_cast<WORD>(bits);
    w.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    w.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) WaveMiniport::GetDeviceDescription(PDEVICE_DESCRIPTION d)
{
    RtlZeroMemory(d, sizeof(*d));
    d->Master = TRUE;
    d->ScatterGather = TRUE;
    d->Dma32BitAddresses = TRUE;
    d->InterfaceType = PCIBus;
    d->MaximumLength = MAXULONG;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
WaveMiniport::NewStream(PMINIPORTWAVERTSTREAM* out, PPORTWAVERTSTREAM port, ULONG pin, BOOLEAN capture,
                        PKSDATAFORMAT format)
{
    *out = nullptr;
    if (pin != WAVE_PIN_STREAM || (capture != FALSE) != m_capture) return STATUS_INVALID_PARAMETER;
    const ULONG bits = FormatBits(format);
    if (!bits) return STATUS_NO_MATCH;
    const NTSTATUS status = CableClaim(m_capture);
    if (!NT_SUCCESS(status)) return status;
    auto* stream = new WaveStream(m_capture, bits, port);
    if (!stream) {
        CableRelease(m_capture);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *out = static_cast<IMiniportWaveRTStreamNotification*>(stream);
    return STATUS_SUCCESS;
}

} // namespace

NTSTATUS CreateWaveMiniport(bool capture, PUNKNOWN* out)
{
    auto* m = new WaveMiniport(capture);
    if (!m) return STATUS_INSUFFICIENT_RESOURCES;
    *out = static_cast<IMiniportWaveRT*>(m);
    return STATUS_SUCCESS;
}
