/**
 * @file process_cache.c
 * @brief Process cache + KDDEBUGGER_DATA64 extraction.
 *
 * Uses KeCapturePersistentThreadState to fill a crash dump header, then
 * copies KDDEBUGGER_DATA64 from offset 0x2080. This gives us
 * version-independent offsets (DirectoryTableBase, PteBase,
 * KiProcessorBlock, etc.) without hardcoding.
 */
#include "process_cache.h"
#include "../util/log.h"

#include <ntddk.h>
#include <intrin.h>

NTSYSAPI
VOID
NTAPI
RtlCaptureContext(
    _Out_ PCONTEXT ContextRecord
    );

PROCESS_CACHE       g_ProcessCache  = { 0 };
HV_DYNAMIC_OFFSETS  g_DynOffsets    = { 0 };

/*
 *  KDDEBUGGER_DATA64 constants
 */
#define KDDEBUGGER_DATA_OFFSET  0x2080
#define DUMP_BLOCK_SIZE         0x40000

/* Minimal DUMP_HEADER - we only need the block so KeCapture can fill it */
typedef struct _HV_DUMP_HEADER {
    ULONG       Signature;
    ULONG       ValidDump;
    ULONG       MajorVersion;
    ULONG       MinorVersion;
    ULONG_PTR   DirectoryTableBase;
    ULONG_PTR   PfnDataBase;
    PLIST_ENTRY PsLoadedModuleList;
    PLIST_ENTRY PsActiveProcessHead;
    ULONG       MachineImageType;
    ULONG       NumberProcessors;
    ULONG       BugCheckCode;
    ULONG_PTR   BugCheckParameter1;
    ULONG_PTR   BugCheckParameter2;
    ULONG_PTR   BugCheckParameter3;
    ULONG_PTR   BugCheckParameter4;
    CHAR        VersionUser[32];
} HV_DUMP_HEADER;

/* Minimal DBGKD_DEBUG_DATA_HEADER64 */
typedef struct _HV_DBGKD_HEADER64 {
    LIST_ENTRY64    List;
    ULONG           OwnerTag;
    ULONG           Size;
} HV_DBGKD_HEADER64;

/*
 * Partial KDDEBUGGER_DATA64 - only the fields we actually use.
 * Full structure is ~600 bytes; we copy the whole thing but only read
 * the fields below.
 */
typedef struct _HV_KDDEBUGGER_DATA64 {
    HV_DBGKD_HEADER64 Header;              /* +0x000 */
    ULONG64 KernBase;                       /* +0x018 */
    ULONG64 BreakpointWithStatus;           /* +0x020 */
    ULONG64 SavedContext;                   /* +0x028 */
    USHORT  ThCallbackStack;                /* +0x030 */
    USHORT  NextCallback;                   /* +0x032 */
    USHORT  FramePointer;                   /* +0x034 */
    USHORT  PaeEnabled;                     /* +0x036 */
    ULONG64 KiCallUserMode;                /* +0x038 */
    ULONG64 KeUserCallbackDispatcher;       /* +0x040 */
    ULONG64 PsLoadedModuleList;             /* +0x048 */
    ULONG64 PsActiveProcessHead;           /* +0x050 */
    ULONG64 PspCidTable;                   /* +0x058 */
    ULONG64 ExpSystemResourcesList;         /* +0x060 */
    ULONG64 ExpPagedPoolDescriptor;         /* +0x068 */
    ULONG64 ExpNumberOfPagedPools;          /* +0x070 */
    ULONG64 KeTimeIncrement;                /* +0x078 */
    ULONG64 KeBugCheckCallbackListHead;     /* +0x080 */
    ULONG64 KiBugcheckData;                 /* +0x088 */
    ULONG64 IopErrorLogListHead;            /* +0x090 */
    ULONG64 ObpRootDirectoryObject;         /* +0x098 */
    ULONG64 ObpTypeObjectType;              /* +0x0A0 */
    ULONG64 MmSystemCacheStart;             /* +0x0A8 */
    ULONG64 MmSystemCacheEnd;               /* +0x0B0 */
    ULONG64 MmSystemCacheWs;                /* +0x0B8 */
    ULONG64 MmPfnDatabase;                  /* +0x0C0 */
    ULONG64 MmSystemPtesStart;              /* +0x0C8 */
    ULONG64 MmSystemPtesEnd;                /* +0x0D0 */
    ULONG64 MmSubsectionBase;               /* +0x0D8 */
    ULONG64 MmNumberOfPagingFiles;           /* +0x0E0 */
    ULONG64 MmLowestPhysicalPage;            /* +0x0E8 */
    ULONG64 MmHighestPhysicalPage;           /* +0x0F0 */
    ULONG64 MmNumberOfPhysicalPages;         /* +0x0F8 */
    ULONG64 MmMaximumNonPagedPoolInBytes;    /* +0x100 */
    ULONG64 MmNonPagedSystemStart;           /* +0x108 */
    ULONG64 MmNonPagedPoolStart;             /* +0x110 */
    ULONG64 MmNonPagedPoolEnd;               /* +0x118 */
    ULONG64 MmPagedPoolStart;                /* +0x120 */
    ULONG64 MmPagedPoolEnd;                  /* +0x128 */
    ULONG64 MmPagedPoolInformation;          /* +0x130 */
    ULONG64 MmPageSize;                      /* +0x138 */
    ULONG64 MmSizeOfPagedPoolInBytes;        /* +0x140 */
    ULONG64 MmTotalCommitLimit;              /* +0x148 */
    ULONG64 MmTotalCommittedPages;           /* +0x150 */
    ULONG64 MmSharedCommit;                  /* +0x158 */
    ULONG64 MmDriverCommit;                  /* +0x160 */
    ULONG64 MmProcessCommit;                 /* +0x168 */
    ULONG64 MmPagedPoolCommit;               /* +0x170 */
    ULONG64 MmExtendedCommit;                /* +0x178 */
    ULONG64 MmZeroedPageListHead;            /* +0x180 */
    ULONG64 MmFreePageListHead;              /* +0x188 */
    ULONG64 MmStandbyPageListHead;           /* +0x190 */
    ULONG64 MmModifiedPageListHead;          /* +0x198 */
    ULONG64 MmModifiedNoWritePageListHead;   /* +0x1A0 */
    ULONG64 MmAvailablePages;                /* +0x1A8 */
    ULONG64 MmResidentAvailablePages;        /* +0x1B0 */
    ULONG64 PoolTrackTable;                  /* +0x1B8 */
    ULONG64 NonPagedPoolDescriptor;          /* +0x1C0 */
    ULONG64 MmHighestUserAddress;            /* +0x1C8 */
    ULONG64 MmSystemRangeStart;              /* +0x1D0 */
    ULONG64 MmUserProbeAddress;              /* +0x1D8 */
    ULONG64 KdPrintCircularBuffer;           /* +0x1E0 */
    ULONG64 KdPrintCircularBufferEnd;        /* +0x1E8 */
    ULONG64 KdPrintWritePointer;             /* +0x1F0 */
    ULONG64 KdPrintRolloverCount;            /* +0x1F8 */
    ULONG64 MmLoadedUserImageList;           /* +0x200 */
    ULONG64 NtBuildLab;                      /* +0x208 */
    ULONG64 KiNormalSystemCall;              /* +0x210 */
    ULONG64 KiProcessorBlock;               /* +0x218 */
    ULONG64 MmUnloadedDrivers;               /* +0x220 */
    ULONG64 MmLastUnloadedDriver;            /* +0x228 */
    ULONG64 MmTriageActionTaken;             /* +0x230 */
    ULONG64 MmSpecialPoolTag;                /* +0x238 */
    ULONG64 KernelVerifier;                  /* +0x240 */
    ULONG64 MmVerifierData;                  /* +0x248 */
    ULONG64 MmAllocatedNonPagedPool;         /* +0x250 */
    ULONG64 MmPeakCommitment;                /* +0x258 */
    ULONG64 MmTotalCommitLimitMaximum;       /* +0x260 */
    ULONG64 CmNtCSDVersion;                  /* +0x268 */
    ULONG64 MmPhysicalMemoryBlock;           /* +0x270 */
    ULONG64 MmSessionBase;                   /* +0x278 */
    ULONG64 MmSessionSize;                   /* +0x280 */
    ULONG64 MmSystemParentTablePage;         /* +0x288 */
    ULONG64 MmVirtualTranslationBase;        /* +0x290 */
    USHORT  OffsetKThreadNextProcessor;      /* +0x298 */
    USHORT  OffsetKThreadTeb;                /* +0x29A */
    USHORT  OffsetKThreadKernelStack;         /* +0x29C */
    USHORT  OffsetKThreadInitialStack;        /* +0x29E */
    USHORT  OffsetKThreadApcProcess;          /* +0x2A0 */
    USHORT  OffsetKThreadState;              /* +0x2A2 */
    USHORT  OffsetKThreadBStore;             /* +0x2A4 */
    USHORT  OffsetKThreadBStoreLimit;        /* +0x2A6 */
    USHORT  SizeEProcess;                    /* +0x2A8 */
    USHORT  OffsetEprocessPeb;               /* +0x2AA */
    USHORT  OffsetEprocessParentCID;         /* +0x2AC */
    USHORT  OffsetEprocessDirectoryTableBase;/* +0x2AE */
    USHORT  SizePrcb;                        /* +0x2B0 */
    USHORT  OffsetPrcbDpcRoutine;            /* +0x2B2 */
    USHORT  OffsetPrcbCurrentThread;         /* +0x2B4 */
    USHORT  OffsetPrcbMhz;                   /* +0x2B6 */
    USHORT  OffsetPrcbCpuType;               /* +0x2B8 */
    USHORT  OffsetPrcbVendorString;          /* +0x2BA */
    USHORT  OffsetPrcbProcStateContext;      /* +0x2BC */
    USHORT  OffsetPrcbNumber;                /* +0x2BE */
    USHORT  SizeEThread;                     /* +0x2C0 */
    USHORT  _Pad1;                           /* +0x2C2 (alignment) */
    ULONG   _Pad2;                           /* +0x2C4 (alignment) */
    ULONG64 KdPrintCircularBufferPtr;        /* +0x2C8 */
    ULONG64 KdPrintBufferSize;               /* +0x2D0 */
    ULONG64 KeLoaderBlock;                   /* +0x2D8 */
    USHORT  SizePcr;                         /* +0x2E0 */
    USHORT  OffsetPcrSelfPcr;                /* +0x2E2 */
    USHORT  OffsetPcrCurrentPrcb;            /* +0x2E4 */
    USHORT  OffsetPcrContainedPrcb;          /* +0x2E6 */
    USHORT  OffsetPcrInitialBStore;          /* +0x2E8 */
    USHORT  OffsetPcrBStoreLimit;            /* +0x2EA */
    USHORT  OffsetPcrInitialStack;           /* +0x2EC */
    USHORT  OffsetPcrStackLimit;             /* +0x2EE */
    USHORT  OffsetPrcbPcrPage;               /* +0x2F0 */
    USHORT  OffsetPrcbProcStateSpecialReg;   /* +0x2F2 */
    USHORT  GdtR0Code;                       /* +0x2F4 */
    USHORT  GdtR0Data;                       /* +0x2F6 */
    USHORT  GdtR0Pcr;                        /* +0x2F8 */
    USHORT  GdtR3Code;                       /* +0x2FA */
    USHORT  GdtR3Data;                       /* +0x2FC */
    USHORT  GdtR3Teb;                        /* +0x2FE */
    USHORT  GdtLdt;                          /* +0x300 */
    USHORT  GdtTss;                          /* +0x302 */
    USHORT  Gdt64R3CmCode;                   /* +0x304 */
    USHORT  Gdt64R3CmTeb;                    /* +0x306 */
    ULONG64 IopNumTriageDumpDataBlocks;      /* +0x308 */
    ULONG64 IopTriageDumpDataBlocks;         /* +0x310 */
    ULONG64 VfCrashDataBlock;                /* +0x318 */
    ULONG64 MmBadPagesDetected;              /* +0x320 */
    ULONG64 MmZeroedPageSingleBitErrorsDetected; /* +0x328 */
    ULONG64 EtwpDebuggerData;                /* +0x330 */
    USHORT  OffsetPrcbContext;               /* +0x338 */
    USHORT  OffsetPrcbMaxBreakpoints;        /* +0x33A */
    USHORT  OffsetPrcbMaxWatchpoints;        /* +0x33C */
    USHORT  _Pad3;                           /* +0x33E */
    ULONG   OffsetKThreadStackLimit;         /* +0x340 */
    ULONG   OffsetKThreadStackBase;          /* +0x344 */
    ULONG   OffsetKThreadQueueListEntry;     /* +0x348 */
    ULONG   OffsetEThreadIrpList;            /* +0x34C */
    USHORT  OffsetPrcbIdleThread;            /* +0x350 */
    USHORT  OffsetPrcbNormalDpcState;        /* +0x352 */
    USHORT  OffsetPrcbDpcStack;              /* +0x354 */
    USHORT  OffsetPrcbIsrStack;              /* +0x356 */
    USHORT  SizeKDPC_STACK_FRAME;            /* +0x358 */
    USHORT  OffsetKPriQueueThreadListHead;   /* +0x35A */
    USHORT  OffsetKThreadWaitReason;          /* +0x35C */
    USHORT  Padding;                         /* +0x35E */
    ULONG64 PteBase;                         /* +0x360 */
} HV_KDDEBUGGER_DATA64;

typedef LONG64
(NTAPI *PFN_KE_CAPTURE_PERSISTENT_THREAD_STATE)(
    PCONTEXT    Context,
    PVOID       Thread,
    ULONG64     Arg3,
    ULONG64     Arg4,
    ULONG64     Arg5,
    ULONG64     Arg6,
    ULONG64     Arg7,
    PVOID       DumpHeader
    );

VOID
ProcessCacheInit(
    VOID
    )
{
    RtlZeroMemory(&g_ProcessCache, sizeof(g_ProcessCache));
}

VOID
ProcessCacheLock(
    VOID
    )
{
    while (_InterlockedCompareExchange(&g_ProcessCache.Lock, 1, 0) != 0)
    {
        _mm_pause();
    }
}

VOID
ProcessCacheUnlock(
    VOID
    )
{
    _InterlockedExchange(&g_ProcessCache.Lock, 0);
}

VOID
ProcessCacheUpdate(
    _In_ UINT64 Eprocess,
    _In_ UINT64 Cr3,
    _In_ UINT32 ProcessId
    )
{
    LONG i;
    LONG Count;

    if (Eprocess == 0)
        return;

    ProcessCacheLock();

    Count = g_ProcessCache.Count;

    for (i = 0; i < Count; i++)
    {
        if (g_ProcessCache.Entries[i].Eprocess == Eprocess)
        {
            g_ProcessCache.Entries[i].DirectoryBase = Cr3;
            if (ProcessId != 0)
                g_ProcessCache.Entries[i].ProcessId = ProcessId;
            ProcessCacheUnlock();
            return;
        }
    }

    if (Count < PROCESS_CACHE_MAX_ENTRIES)
    {
        g_ProcessCache.Entries[Count].Eprocess      = Eprocess;
        g_ProcessCache.Entries[Count].DirectoryBase  = Cr3;
        g_ProcessCache.Entries[Count].ProcessId      = ProcessId;
        _InterlockedIncrement(&g_ProcessCache.Count);
    }

    ProcessCacheUnlock();
}

UINT64
ProcessCacheGetCr3(
    _In_ UINT64 Eprocess
    )
{
    LONG i;
    LONG Count;

    ProcessCacheLock();

    Count = g_ProcessCache.Count;

    for (i = 0; i < Count; i++)
    {
        if (g_ProcessCache.Entries[i].Eprocess == Eprocess)
        {
            UINT64 Cr3 = g_ProcessCache.Entries[i].DirectoryBase;
            ProcessCacheUnlock();
            return Cr3;
        }
    }

    ProcessCacheUnlock();
    return 0;
}

UINT64
ProcessCacheGetEprocess(
    _In_ UINT32 ProcessId
    )
{
    LONG i;
    LONG Count;

    if (ProcessId == 0)
        return 0;

    ProcessCacheLock();

    Count = g_ProcessCache.Count;

    for (i = 0; i < Count; i++)
    {
        if (g_ProcessCache.Entries[i].ProcessId == ProcessId)
        {
            UINT64 Eprocess = g_ProcessCache.Entries[i].Eprocess;
            ProcessCacheUnlock();
            return Eprocess;
        }
    }

    ProcessCacheUnlock();
    return 0;
}

VOID
ProcessCacheRemove(
    _In_ UINT64 Eprocess
    )
{
    LONG i;
    LONG Count;

    ProcessCacheLock();

    Count = g_ProcessCache.Count;

    for (i = 0; i < Count; i++)
    {
        if (g_ProcessCache.Entries[i].Eprocess == Eprocess)
        {
            /* Move last entry into this slot */
            Count--;
            if (i < Count)
            {
                g_ProcessCache.Entries[i] = g_ProcessCache.Entries[Count];
            }
            RtlZeroMemory(&g_ProcessCache.Entries[Count],
                           sizeof(EPROCESS_CACHED));
            _InterlockedDecrement(&g_ProcessCache.Count);
            break;
        }
    }

    ProcessCacheUnlock();
}

NTSTATUS
DynOffsetsInit(
    VOID
    )
{
    UNICODE_STRING FuncName;
    PFN_KE_CAPTURE_PERSISTENT_THREAD_STATE pKeCapture;
    PUCHAR DumpBuffer;
    PCONTEXT Ctx;
    HV_KDDEBUGGER_DATA64 *Kd;

    RtlInitUnicodeString(&FuncName, L"KeCapturePersistentThreadState");
    pKeCapture = (PFN_KE_CAPTURE_PERSISTENT_THREAD_STATE)
                     MmGetSystemRoutineAddress(&FuncName);

    if (pKeCapture == NULL)
    {
        HvLog("DynOffsetsInit: KeCapturePersistentThreadState not found\n");
        return STATUS_NOT_FOUND;
    }

    DumpBuffer = (PUCHAR)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, DUMP_BLOCK_SIZE, 'pmuD');

    Ctx = (PCONTEXT)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, sizeof(CONTEXT), 'xtcD');

    if (DumpBuffer == NULL || Ctx == NULL)
    {
        if (DumpBuffer) ExFreePoolWithTag(DumpBuffer, 'pmuD');
        if (Ctx) ExFreePoolWithTag(Ctx, 'xtcD');
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(DumpBuffer, DUMP_BLOCK_SIZE);
    RtlZeroMemory(Ctx, sizeof(CONTEXT));
    Ctx->ContextFlags = CONTEXT_FULL;

    RtlCaptureContext(Ctx);
    pKeCapture(Ctx, NULL, 0, 0, 0, 0, 0, DumpBuffer);

    Kd = (HV_KDDEBUGGER_DATA64 *)(DumpBuffer + KDDEBUGGER_DATA_OFFSET);

    g_DynOffsets.EprocessDirectoryTableBase = Kd->OffsetEprocessDirectoryTableBase;
    g_DynOffsets.PrcbCurrentThread          = Kd->OffsetPrcbCurrentThread;
    g_DynOffsets.KThreadApcProcess          = Kd->OffsetKThreadApcProcess;
    g_DynOffsets.KiProcessorBlock           = Kd->KiProcessorBlock;
    g_DynOffsets.PsActiveProcessHead        = Kd->PsActiveProcessHead;
    g_DynOffsets.MmPfnDatabase              = Kd->MmPfnDatabase;
    g_DynOffsets.PteBase                    = Kd->PteBase;

    HvLog("DynOffsets: DTB=0x%X, PrcbCurThread=0x%X, KThApcProc=0x%X, KiProcBlock=0x%llX\n",
          (UINT32)g_DynOffsets.EprocessDirectoryTableBase,
          (UINT32)g_DynOffsets.PrcbCurrentThread,
          (UINT32)g_DynOffsets.KThreadApcProcess,
          g_DynOffsets.KiProcessorBlock);
    HvLog("DynOffsets: PsActiveProcessHead=0x%llX, PteBase=0x%llX\n",
          g_DynOffsets.PsActiveProcessHead,
          g_DynOffsets.PteBase);

    ExFreePoolWithTag(DumpBuffer, 'pmuD');
    ExFreePoolWithTag(Ctx, 'xtcD');

    if (g_DynOffsets.EprocessDirectoryTableBase == 0)
    {
        HvLog("DynOffsetsInit: OffsetEprocessDirectoryTableBase is 0, using fallback 0x28\n");
        g_DynOffsets.EprocessDirectoryTableBase = 0x28;
    }

    if (g_DynOffsets.KThreadApcProcess == 0)
    {
        HvLog("DynOffsetsInit: KThreadApcProcess is 0, using fallback 0xB8\n");
        g_DynOffsets.KThreadApcProcess = 0xB8;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
DynOffsetsInitEprocess(
    VOID
    )
{
    UNICODE_STRING FuncName;
    PUCHAR Routine;

    /*
     * PsGetProcessId:
     *   mov rax, [rcx + XXXh]   ; 48 8B 81 XX XX 00 00
     * XXX = UniqueProcessId offset.
     * ActiveProcessLinks = UniqueProcessId + 8.
     */
    RtlInitUnicodeString(&FuncName, L"PsGetProcessId");
    Routine = (PUCHAR)MmGetSystemRoutineAddress(&FuncName);

    if (Routine == NULL)
    {
        HvLog("DynOffsetsInitEprocess: PsGetProcessId not found\n");
        return STATUS_NOT_FOUND;
    }

    g_DynOffsets.EprocessUniqueProcessId = *(UINT32 *)(Routine + 3);
    g_DynOffsets.EprocessActiveProcessLinks =
        g_DynOffsets.EprocessUniqueProcessId + 8;

    HvLog("DynOffsets: UniqueProcessId=0x%X, ActiveProcessLinks=0x%X\n",
          g_DynOffsets.EprocessUniqueProcessId,
          g_DynOffsets.EprocessActiveProcessLinks);

    return STATUS_SUCCESS;
}
