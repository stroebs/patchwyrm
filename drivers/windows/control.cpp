// Control device \\.\Patchwyrm. PortCls owns the driver's dispatch table, so
// its handlers are wrapped and only requests for our own device are taken.
#include "driver.h"
#include <wdmsec.h>

namespace {

PDEVICE_OBJECT g_control;
PFILE_OBJECT volatile g_pusher; // the one handle allowed to feed audio
PDRIVER_DISPATCH g_next[IRP_MJ_MAXIMUM_FUNCTION + 1];
FAST_IO_DISPATCH g_fastIo;
PFAST_IO_DEVICE_CONTROL g_nextFastIoControl;

DECLARE_CONST_UNICODE_STRING(kDeviceName, L"\\Device\\Patchwyrm");
DECLARE_CONST_UNICODE_STRING(kLinkName, L"\\DosDevices\\Patchwyrm");
// SYSTEM and administrators: full. Interactively logged-on users: read/write.
DECLARE_CONST_UNICODE_STRING(kSddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)");
// {6A3F6E0B-5D0E-4C55-9B52-3F1D7B0C2A11}
const GUID kControlClass = {0x6a3f6e0b, 0x5d0e, 0x4c55, {0x9b, 0x52, 0x3f, 0x1d, 0x7b, 0x0c, 0x2a, 0x11}};

NTSTATUS Complete(PIRP irp, NTSTATUS status, ULONG_PTR info = 0)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

NTSTATUS HandleIoctl(PIRP irp, PIO_STACK_LOCATION sp)
{
    void* const buffer = irp->AssociatedIrp.SystemBuffer;
    const ULONG in = sp->Parameters.DeviceIoControl.InputBufferLength;
    const ULONG out = sp->Parameters.DeviceIoControl.OutputBufferLength;

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case WYRM_IOCTL_GET_STATUS: {
        if (out < sizeof(wyrm_status)) return Complete(irp, STATUS_BUFFER_TOO_SMALL);
        CableGetStatus(static_cast<wyrm_status*>(buffer));
        return Complete(irp, STATUS_SUCCESS, sizeof(wyrm_status));
    }
    case WYRM_IOCTL_SET_LEVELS: {
        if (in != sizeof(wyrm_levels_msg)) return Complete(irp, STATUS_INVALID_PARAMETER);
        CableSetLevels(static_cast<const wyrm_levels_msg*>(buffer));
        return Complete(irp, STATUS_SUCCESS);
    }
    case WYRM_IOCTL_PUSH_AUX: {
        constexpr ULONG frameBytes = WYRM_CHANNELS * sizeof(wyrm_s32);
        if (!in || in % frameBytes || in / frameBytes > WYRM_MAX_PUSH_FRAMES)
            return Complete(irp, STATUS_INVALID_PARAMETER);
        if (out < sizeof(wyrm_push_result)) return Complete(irp, STATUS_BUFFER_TOO_SMALL);
        const PVOID owner = InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile*>(&g_pusher), sp->FileObject, nullptr);
        if (owner && owner != sp->FileObject) return Complete(irp, STATUS_DEVICE_BUSY);
        // METHOD_BUFFERED: input and output share the buffer, so build the
        // reply on the side.
        wyrm_push_result result = {};
        CablePush(static_cast<const wyrm_s32*>(buffer), in / frameBytes, &result);
        RtlCopyMemory(buffer, &result, sizeof(result));
        return Complete(irp, STATUS_SUCCESS, sizeof(result));
    }
    default:
        return Complete(irp, STATUS_INVALID_DEVICE_REQUEST);
    }
}

DRIVER_DISPATCH Dispatch;
NTSTATUS Dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    // DeviceType is unique to the control device, and unlike g_control stays
    // valid for handles that outlive the audio device.
    if (device->DeviceType != 0x8000) return g_next[sp->MajorFunction](device, irp);

    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
        return Complete(irp, STATUS_SUCCESS);
    case IRP_MJ_CLEANUP:
        if (InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&g_pusher), nullptr,
                                              sp->FileObject) == sp->FileObject)
            CableDropAux();
        return Complete(irp, STATUS_SUCCESS);
    case IRP_MJ_CLOSE:
        return Complete(irp, STATUS_SUCCESS);
    case IRP_MJ_DEVICE_CONTROL:
        // After removal the device object lingers for open handles only.
        if (device != g_control) return Complete(irp, STATUS_DEVICE_REMOVED);
        return HandleIoctl(irp, sp);
    default:
        return Complete(irp, STATUS_INVALID_DEVICE_REQUEST);
    }
}

FAST_IO_DEVICE_CONTROL FastIoControl;
#pragma warning(suppress : 6101)
BOOLEAN FastIoControl(PFILE_OBJECT file, BOOLEAN wait, PVOID in, ULONG inLen, PVOID out, ULONG outLen,
                      ULONG code, PIO_STATUS_BLOCK iosb, PDEVICE_OBJECT device)
{
    // FALSE sends the I/O manager down the IRP path; the outputs stay unread.
    if (device->DeviceType == 0x8000) return FALSE;
    return g_nextFastIoControl(file, wait, in, inLen, out, outLen, code, iosb, device);
}

} // namespace

void ControlHookDispatch(PDRIVER_OBJECT driver)
{
    static const UCHAR hooked[] = {IRP_MJ_CREATE, IRP_MJ_CLEANUP, IRP_MJ_CLOSE, IRP_MJ_DEVICE_CONTROL};
    for (UCHAR major : hooked) {
        g_next[major] = driver->MajorFunction[major];
        driver->MajorFunction[major] = Dispatch;
    }
    // Kernel Streaming's fast path assumes a KS object behind every handle.
    if (driver->FastIoDispatch && driver->FastIoDispatch->FastIoDeviceControl) {
        const ULONG size = min(driver->FastIoDispatch->SizeOfFastIoDispatch, ULONG(sizeof(g_fastIo)));
        RtlCopyMemory(&g_fastIo, driver->FastIoDispatch, size);
        g_fastIo.SizeOfFastIoDispatch = size;
        g_nextFastIoControl = g_fastIo.FastIoDeviceControl;
        g_fastIo.FastIoDeviceControl = FastIoControl;
        driver->FastIoDispatch = &g_fastIo;
    }
}

NTSTATUS ControlCreate(PDRIVER_OBJECT driver)
{
    PDEVICE_OBJECT device = nullptr;
    NTSTATUS status = IoCreateDeviceSecure(driver, 0, const_cast<PUNICODE_STRING>(&kDeviceName), 0x8000,
                                           FILE_DEVICE_SECURE_OPEN, FALSE, &kSddl, &kControlClass, &device);
    if (!NT_SUCCESS(status)) return status;
    status = IoCreateSymbolicLink(const_cast<PUNICODE_STRING>(&kLinkName),
                                  const_cast<PUNICODE_STRING>(&kDeviceName));
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(device);
        return status;
    }
    g_control = device;
    device->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

void ControlDelete()
{
    if (!g_control) return;
    PDEVICE_OBJECT device = g_control;
    g_control = nullptr;
    IoDeleteSymbolicLink(const_cast<PUNICODE_STRING>(&kLinkName));
    IoDeleteDevice(device);
}
