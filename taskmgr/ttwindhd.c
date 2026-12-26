// SPDX-License-Identifier: Apache-2.0
//
// ttwindhd.sys - keeps the Task Manager view out of Device Manager
//
// A card needs a second device, because only a driver of the graphics kernel
// gets into Task Manager (ttwindtm.c). People should see one entry per card
// in Device Manager, the card itself. This filter below ttwindtm.sys answers
// IRP_MN_QUERY_PNP_DEVICE_STATE with PNP_DEVICE_DONT_DISPLAY_IN_UI, through
// WDF_DEVICE_STATE.DontDisplayInUI; "View > Show hidden devices" still shows
// the device. Everything else passes through.

#include <ntddk.h>
#include <wdf.h>

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddDevice;

#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, AddDevice)

static NTSTATUS AddDevice(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_DEVICE_STATE state;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    PAGED_CODE();

    WdfFdoInitSetFilter(Init);
    status = WdfDeviceCreate(&Init, WDF_NO_OBJECT_ATTRIBUTES, &device);
    if (NT_SUCCESS(status)) {
        WDF_DEVICE_STATE_INIT(&state);
        state.DontDisplayInUI = WdfTrue;
        WdfDeviceSetDeviceState(device, &state);
    }
    return status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AddDevice);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
