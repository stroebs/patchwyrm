// Glue between PortCls and the portable cable engine: locking, the clock and
// the timer that keeps audio moving when nobody asks for a position.
#include "driver.h"

namespace {

constexpr ULONG kMaxEvents = 8;
constexpr LONGLONG kTickHns = 10000; // 1 ms, in 100 ns units

struct Direction {
    volatile LONG claimed;
    PKEVENT events[kMaxEvents];
};

wyrm_cable g_cable;
KSPIN_LOCK g_lock;
PEX_TIMER g_timer;
Direction g_dir[2];
bool g_ticking;

class Lock {
public:
    Lock() { KeAcquireSpinLock(&g_lock, &m_irql); }
    ~Lock() { KeReleaseSpinLock(&g_lock, m_irql); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

private:
    KIRQL m_irql;
};

wyrm_stream& StreamFor(bool capture) { return capture ? g_cable.capture : g_cable.render; }

void Signal(const Direction& d)
{
    for (PKEVENT e : d.events)
        if (e) KeSetEvent(e, EVENT_INCREMENT, FALSE);
}

// Lock held.
void AdvanceLocked()
{
    const wyrm_u32 notify = wyrm_cable_advance(&g_cable, KeQueryPerformanceCounter(nullptr).QuadPart);
    if (notify & WYRM_NOTIFY_RENDER) Signal(g_dir[0]);
    if (notify & WYRM_NOTIFY_CAPTURE) Signal(g_dir[1]);
}

// Lock held. The timer only runs while a stream does.
void UpdateTimerLocked()
{
    const bool want = g_cable.render.running || g_cable.capture.running;
    if (want == g_ticking || !g_timer) return;
    g_ticking = want;
    if (want)
        ExSetTimer(g_timer, -kTickHns, kTickHns, nullptr);
    else
        ExCancelTimer(g_timer, nullptr);
}

EXT_CALLBACK OnTick;
void OnTick(PEX_TIMER, PVOID)
{
    Lock lock;
    AdvanceLocked();
}

} // namespace

NTSTATUS CableStart()
{
    LARGE_INTEGER freq;
    KeQueryPerformanceCounter(&freq);
    KeInitializeSpinLock(&g_lock);
    RtlZeroMemory(g_dir, sizeof(g_dir));
    g_ticking = false;
    wyrm_cable_init(&g_cable, freq.QuadPart);
    g_timer = ExAllocateTimer(OnTick, nullptr, EX_TIMER_HIGH_RESOLUTION);
    return g_timer ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

void CableStop()
{
    if (g_timer) {
        ExDeleteTimer(g_timer, TRUE, TRUE, nullptr);
        g_timer = nullptr;
    }
}

NTSTATUS CableClaim(bool capture)
{
    return InterlockedCompareExchange(&g_dir[capture].claimed, 1, 0) == 0 ? STATUS_SUCCESS
                                                                         : STATUS_DEVICE_BUSY;
}

void CableRelease(bool capture)
{
    {
        Lock lock;
        RtlZeroMemory(g_dir[capture].events, sizeof(g_dir[capture].events));
    }
    InterlockedExchange(&g_dir[capture].claimed, 0);
}

void CableSetBuffer(bool capture, void* buffer, ULONG frames, ULONG bits, ULONG notifications)
{
    Lock lock;
    AdvanceLocked();
    wyrm_stream& s = StreamFor(capture);
    s.running = 0;
    s.buffer = buffer;
    s.frames = frames;
    s.bits = bits;
    s.position = 0;
    s.notify_frames = notifications ? frames / notifications : 0;
    UpdateTimerLocked();
}

void CableSetRunning(bool capture, bool running, bool rewind)
{
    Lock lock;
    AdvanceLocked();
    wyrm_stream& s = StreamFor(capture);
    s.running = running && s.buffer && s.frames;
    if (rewind) s.position = 0;
    if (capture && !s.running) wyrm_cable_aux_reset(&g_cable);
    UpdateTimerLocked();
}

ULONG CablePosition(bool capture)
{
    Lock lock;
    AdvanceLocked();
    return StreamFor(capture).position;
}

NTSTATUS CableAddEvent(bool capture, PKEVENT event)
{
    Lock lock;
    for (PKEVENT& e : g_dir[capture].events) {
        if (!e) {
            e = event;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS CableRemoveEvent(bool capture, PKEVENT event)
{
    Lock lock;
    for (PKEVENT& e : g_dir[capture].events) {
        if (e == event) {
            e = nullptr;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_NOT_FOUND;
}

void CableGetStatus(wyrm_status* st)
{
    Lock lock;
    AdvanceLocked();
    st->version = WYRM_PROTOCOL_VERSION;
    st->render_active = g_cable.render.running != 0;
    st->capture_active = g_cable.capture.running != 0;
    st->aux_fill = wyrm_cable_aux_fill(&g_cable);
    st->aux_underruns = g_cable.aux_underruns;
    st->app_gain = g_cable.app_gain.target;
    st->aux_gain = g_cable.aux_gain.target;
    st->peak_app = g_cable.peak_app;
    st->peak_aux = g_cable.peak_aux;
    st->peak_out = g_cable.peak_out;
    g_cable.peak_app = g_cable.peak_aux = g_cable.peak_out = 0;
}

void CableSetLevels(const wyrm_levels_msg* levels)
{
    const auto clamp = [](int v) { return v < 0 ? 0 : v > WYRM_GAIN_MAX ? WYRM_GAIN_MAX : v; };
    Lock lock;
    g_cable.app_gain.target = clamp(levels->app_gain);
    g_cable.aux_gain.target = clamp(levels->aux_gain);
}

void CablePush(const wyrm_s32* frames, ULONG count, wyrm_push_result* result)
{
    Lock lock;
    AdvanceLocked();
    result->capture_active = g_cable.capture.running != 0;
    result->accepted = result->capture_active ? wyrm_cable_aux_push(&g_cable, frames, count) : 0;
    result->fill = wyrm_cable_aux_fill(&g_cable);
}

void CableDropAux()
{
    Lock lock;
    AdvanceLocked();
    wyrm_cable_aux_reset(&g_cable);
}
