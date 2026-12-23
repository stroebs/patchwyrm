// Driver entry, PnP and subdevice registration.
#include <initguid.h>
#include "driver.h"

extern "C" DRIVER_INITIALIZE DriverEntry;

namespace {

constexpr ULONG kMaxSubdevices = 4;
volatile LONG g_instances;
PDEVICE_OBJECT g_functional;

// Creates port + miniport, binds and registers them. Returns the port.
NTSTATUS InstallSubdevice(PDEVICE_OBJECT device, PIRP irp, PRESOURCELIST resources, PCWSTR name, REFGUID portClass,
                          NTSTATUS (*create)(bool, PUNKNOWN*), bool capture, PUNKNOWN* outPort)
{
    PPORT port = nullptr;
    PUNKNOWN miniport = nullptr;
    NTSTATUS status = PcNewPort(&port, portClass);
    if (NT_SUCCESS(status)) status = create(capture, &miniport);
    if (NT_SUCCESS(status)) status = port->Init(device, irp, miniport, nullptr, resources);
    if (NT_SUCCESS(status)) status = PcRegisterSubdevice(device, const_cast<PWSTR>(name), port);
    if (miniport) miniport->Release();
    if (NT_SUCCESS(status))
        *outPort = port;
    else if (port)
        port->Release();
    return status;
}

NTSTATUS InstallEndpoint(PDEVICE_OBJECT device, PIRP irp, PRESOURCELIST resources, bool capture)
{
    PUNKNOWN wave = nullptr, topo = nullptr;
    NTSTATUS status = InstallSubdevice(device, irp, resources, capture ? L"TopoCapture" : L"TopoRender",
                                       CLSID_PortTopology, CreateTopologyMiniport, capture, &topo);
    if (NT_SUCCESS(status))
        status = InstallSubdevice(device, irp, resources, capture ? L"WaveCapture" : L"WaveRender",
                                  CLSID_PortWaveRT, CreateWaveMiniport, capture, &wave);
    if (NT_SUCCESS(status))
        status = capture ? PcRegisterPhysicalConnection(device, topo, TOPO_PIN_OUT, wave, WAVE_PIN_BRIDGE)
                         : PcRegisterPhysicalConnection(device, wave, WAVE_PIN_BRIDGE, topo, TOPO_PIN_IN);
    if (wave) wave->Release();
    if (topo) topo->Release();
    return status;
}

NTSTATUS NTAPI StartDevice(PDEVICE_OBJECT device, PIRP irp, PRESOURCELIST resources)
{
    PAGED_CODE();
    NTSTATUS status = InstallEndpoint(device, irp, resources, false);
    if (NT_SUCCESS(status)) status = InstallEndpoint(device, irp, resources, true);
    return status;
}

void Teardown()
{
    ControlDelete();
    CableStop();
    g_functional = nullptr;
    InterlockedExchange(&g_instances, 0);
}

DRIVER_ADD_DEVICE AddDevice;
NTSTATUS AddDevice(PDRIVER_OBJECT driver, PDEVICE_OBJECT pdo)
{
    PAGED_CODE();
    if (InterlockedCompareExchange(&g_instances, 1, 0) != 0) return STATUS_DEVICE_ALREADY_ATTACHED;
    NTSTATUS status = CableStart();
    if (NT_SUCCESS(status)) status = ControlCreate(driver);
    if (NT_SUCCESS(status)) status = PcAddAdapterDevice(driver, pdo, StartDevice, kMaxSubdevices, 0);
    if (!NT_SUCCESS(status)) {
        Teardown();
        return status;
    }
    // PcAddAdapterDevice attached the new functional device on top of the PDO.
    g_functional = pdo->AttachedDevice;
    return STATUS_SUCCESS;
}

DRIVER_DISPATCH DispatchPnp;
NTSTATUS DispatchPnp(PDEVICE_OBJECT device, PIRP irp)
{
    // Streams hold handles on the device, so by the time REMOVE arrives they
    // are all closed and the timer can go.
    if (IoGetCurrentIrpStackLocation(irp)->MinorFunction == IRP_MN_REMOVE_DEVICE && device == g_functional)
        Teardown();
    return PcDispatchIrp(device, irp);
}

} // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registryPath)
{
    const NTSTATUS status = PcInitializeAdapterDriver(driver, registryPath, AddDevice);
    if (!NT_SUCCESS(status)) return status;
    driver->MajorFunction[IRP_MJ_PNP] = DispatchPnp;
    ControlHookDispatch(driver);
    return STATUS_SUCCESS;
}
