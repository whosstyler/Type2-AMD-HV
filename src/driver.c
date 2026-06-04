/**
 * @file driver.c
 * @brief Driver entry point. kdmapper-only loader.
 */
#include "core/hv.h"
#include "shared/shared.h"
#include "arch/amd/svm.h"
#include "util/log.h"

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    NTSTATUS Status;

    PVOID DriverBase = NULL;

    UNREFERENCED_PARAMETER(RegistryPath);

    HvLog("DriverEntry\n");

    if (DriverObject != NULL)
    {
        if (*(UINT16 *)DriverObject == 0x5A4D)
        {
            DriverBase = (PVOID)DriverObject;
        }
    }

    if (DriverBase == NULL)
    {
        HvLog("DriverEntry: not loaded via kdmapper (MZ signature missing), refusing to start\n");
        return STATUS_UNSUCCESSFUL;
    }

    Status = HvInitialize(DriverBase);

    if (!NT_SUCCESS(Status))
    {
        HvLog("DriverEntry: HvInitialize failed 0x%08X\n", Status);
        return Status;
    }

    HvLog("DriverEntry: hypervisor active\n");
    return STATUS_SUCCESS;
}
