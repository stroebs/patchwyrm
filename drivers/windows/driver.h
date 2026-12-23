// Patchwyrm Windows driver: shared declarations.
#pragma once

#define PC_IMPLEMENTATION 0
#include <ntddk.h>
#include <windef.h>
#include <portcls.h>
#include <ksmedia.h>
#include "patchwyrm/cable_engine.h"

#define WYRM_TAG 'rywP'

// Pins, identical on both wave filters and mirrored on the topology filters.
enum { WAVE_PIN_STREAM = 0, WAVE_PIN_BRIDGE = 1 };
enum { TOPO_PIN_IN = 0, TOPO_PIN_OUT = 1 };

// ---------------------------------------------------------------------------
// cable.cpp: one global cable, one lock, one timer.
// ---------------------------------------------------------------------------
NTSTATUS CableStart();
void CableStop();

NTSTATUS CableClaim(bool capture);
void CableRelease(bool capture);
void CableSetBuffer(bool capture, void* buffer, ULONG frames, ULONG bits, ULONG notifications);
void CableSetRunning(bool capture, bool running, bool rewind);
ULONG CablePosition(bool capture); // frames
NTSTATUS CableAddEvent(bool capture, PKEVENT event);
NTSTATUS CableRemoveEvent(bool capture, PKEVENT event);

void CableGetStatus(wyrm_status* status);
void CableSetLevels(const wyrm_levels_msg* levels);
void CablePush(const wyrm_s32* frames, ULONG count, wyrm_push_result* result);
void CableDropAux();

// ---------------------------------------------------------------------------
// control.cpp: \\.\Patchwyrm, used by the bridge.
// ---------------------------------------------------------------------------
NTSTATUS ControlCreate(PDRIVER_OBJECT driver);
void ControlDelete();
void ControlHookDispatch(PDRIVER_OBJECT driver);

// ---------------------------------------------------------------------------
// Miniport factories. Each returns an object holding one reference.
// ---------------------------------------------------------------------------
NTSTATUS CreateWaveMiniport(bool capture, PUNKNOWN* out);
NTSTATUS CreateTopologyMiniport(bool capture, PUNKNOWN* out);

// Reference counting and pool allocation for the COM-style objects.
class WyrmObject {
public:
    void* operator new(size_t size) noexcept
    {
        return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, WYRM_TAG);
    }
    void operator delete(void* p) noexcept
    {
        if (p) ExFreePoolWithTag(p, WYRM_TAG);
    }

protected:
    WyrmObject() = default;
    virtual ~WyrmObject() = default;
    ULONG Ref() { return static_cast<ULONG>(InterlockedIncrement(&m_refs)); }
    ULONG Unref()
    {
        const LONG n = InterlockedDecrement(&m_refs);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

private:
    volatile LONG m_refs = 1;
};
