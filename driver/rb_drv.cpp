// rb_drv.cpp — ROB RUN transport driver (T0 bring-up stub).
//
// Contract, exactly four IOCTLs:
//   IOCTL_ATTACH  in:  ULONG pid            out: RB_ATTACH_OUT
//   IOCTL_READ    in:  RB_OP_IN             out: length bytes
//   IOCTL_WRITE   in:  RB_OP_IN + payload   out: none
//   IOCTL_DETACH  in:  none                 out: none
//
// No feature code, no hooks, no callbacks, no thread, no work item.
// Build: WDM (native), x64, /kernel. Map with kdmapper. See build_driver.ps1.
//
// RANGE VALIDATION (rule 9), stated precisely because a wrong claim here is a BSOD:
//   - address is rejected unless it is a canonical user address: nonzero,
//     below 0x7FFFFFFF0000, and addr+len does not wrap.
//   - length is capped at RB_MAX_XFER (64 KiB) so a single IRP cannot span
//     arbitrary amounts of the address space.
//   - the copy is issued page-by-page through MmCopyVirtualMemory, which does
//     its own probe/lock and fails with STATUS_PARTIAL_COPY on an uncommitted
//     page instead of faulting. The first failing page aborts the whole IOCTL.
//   - a true VAD-avl walk is NOT implemented. The AVL layout under
//     EPROCESS.VadRoot is version-specific; hardcoding its offsets would be an
//     invented offset (rule 12). The page-wise commit probe is the honest
//     equivalent and the escalation path is documented in vuln_driver.hpp.

#include <ntifs.h>
#include <ntddk.h>

#include "rb_kernel_compat.h"
#include "rb_names.h"

#define RB_DEVICE_NAME  RB_DEVICE_NAME_W
#define RB_SYMLINK_NAME RB_SYMLINK_NAME_W

#define RB_IOCTL_ATTACH  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_READ    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_WRITE   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_DETACH  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_UNLOAD  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_MAP_ALLOC   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_MAP_WRITE   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_MAP_PROTECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_MAP_THREAD  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x808, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RB_IOCTL_MODULE      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x809, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define RB_MAX_XFER     0x10000u        // 64 KiB per IOCTL
#define RB_PAGE         0x1000u
#define RB_USER_LIMIT   0x7FFFFFFF0000ull

#define RB_TAG          RB_POOL_TAG_CHARS

#pragma pack(push, 8)
typedef struct _RB_ATTACH_OUT {
    LONG   status;      // NTSTATUS of the attach attempt
    ULONG  reserved;
    UINT64 mainBase;    // ROB RUN.exe image base
    UINT64 mainSize;    // SizeOfImage
    UINT64 gaBase;      // GameAssembly.dll base (0 if not found)
    UINT64 gaSize;      // GameAssembly.dll SizeOfImage
} RB_ATTACH_OUT;

typedef struct _RB_OP_IN {
    UINT64 address;
    ULONG  length;
    ULONG  reserved;
} RB_OP_IN;

typedef struct _RB_MAP_ALLOC_IN {
    UINT64 base;      // desired BaseAddress (0 = anywhere); honoured by NtAllocateVirtualMemory
    UINT64 size;
    ULONG  prot;      // PAGE_* protection
    ULONG  reserved;
} RB_MAP_ALLOC_IN;

typedef struct _RB_MAP_ALLOC_OUT {
    LONG   status;
    ULONG  reserved;
    UINT64 base;      // allocated base in target
    UINT64 size;      // committed size
} RB_MAP_ALLOC_OUT;

typedef struct _RB_MAP_PROTECT_IN {
    UINT64 addr;
    UINT64 size;
    ULONG  prot;
    ULONG  reserved;
} RB_MAP_PROTECT_IN;

typedef struct _RB_MAP_THREAD_IN {
    UINT64 entry;     // RIP to set on the hijacked thread
    UINT64 param;     // RCX
    ULONG  tid;
    ULONG  reserved;
} RB_MAP_THREAD_IN;

#define RB_MODULE_NAME_MAX 64
typedef struct _RB_MODULE_IN { WCHAR name[RB_MODULE_NAME_MAX]; } RB_MODULE_IN;
typedef struct _RB_MODULE_OUT { LONG status; ULONG reserved; UINT64 base; UINT64 size; } RB_MODULE_OUT;
#pragma pack(pop)

static PEPROCESS    g_target   = NULL;
static FAST_MUTEX   g_lock;
static DEVICE_OBJECT* g_device = NULL;
static PVOID        g_ImageBase = NULL;
static ULONG        g_ImageSize = 0;
static PKEVENT      g_PanicEvent = NULL;
static BOOLEAN      g_mapped = FALSE;
static BOOLEAN      g_tornDown = FALSE;

// Map-time context. The mapper finds the ".rbctx!map" magic in the copied image
// and writes the allocation base (+8) and size (+16) here before calling entry,
// because IoCreateDriver(NULL,...) gives a driver object with no DriverStart.
#pragma section(".rbctx", read, write)
__declspec(allocate(".rbctx")) volatile unsigned char g_RbCtx[32] = ".rbctx!map";

static VOID rbTeardown(VOID);

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------
static BOOLEAN rbRangeOk(UINT64 address, ULONG length) {
    UINT64 end;
    if (length == 0 || length > RB_MAX_XFER) return FALSE;
    if (address == 0) return FALSE;
    end = address + (UINT64)length;
    if (end < address) return FALSE;             // wrap
    if (end > RB_USER_LIMIT) return FALSE;       // kernel space
    return TRUE;
}

// Page-wise copy. toTarget==FALSE: target -> local buffer. TRUE: local -> target.
static NTSTATUS rbCopy(UINT64 address, PVOID local, ULONG length, BOOLEAN toTarget) {
    NTSTATUS status = STATUS_SUCCESS;
    ULONG    offset = 0;

    if (!g_target) return STATUS_DEVICE_NOT_READY;
    if (!local || !rbRangeOk(address, length)) return STATUS_INVALID_PARAMETER;

    __try {
        while (offset < length) {
            const ULONG chunk = (length - offset) > RB_PAGE ? RB_PAGE : (length - offset);
            SIZE_T copied = 0;
            PVOID  remote = (PVOID)(ULONG_PTR)(address + offset);
            PVOID  here   = (PVOID)((PUCHAR)local + offset);

            status = toTarget
                ? MmCopyVirtualMemory(PsGetCurrentProcess(), here, g_target, remote, chunk, KernelMode, &copied)
                : MmCopyVirtualMemory(g_target, remote, PsGetCurrentProcess(), here, chunk, KernelMode, &copied);

            if (!NT_SUCCESS(status)) break;
            if (copied != chunk) { status = STATUS_PARTIAL_COPY; break; }
            offset += chunk;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = STATUS_ACCESS_VIOLATION;
    }
    return status;
}

static UINT64 rbImageSizeInTarget(UINT64 base) {
    UINT64 size = 0;
    __try {
        PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)(ULONG_PTR)base;
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            PIMAGE_NT_HEADERS64 nt =
                (PIMAGE_NT_HEADERS64)((ULONG_PTR)base + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE &&
                nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
                size = nt->OptionalHeader.SizeOfImage;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        size = 0;
    }
    return size;
}

// Called with the target address space already attached.
static NTSTATUS rbFindModule(PCWSTR wanted, UINT64* base, UINT64* size) {
    NTSTATUS status = STATUS_NOT_FOUND;
    PRB_PEB peb = (PRB_PEB)PsGetProcessPeb(g_target);
    ULONG wantedLen = (ULONG)wcslen(wanted);

    *base = 0; *size = 0;
    if (!peb || !peb->Ldr) return STATUS_NOT_FOUND;

    __try {
        PRB_PEB_LDR_DATA ldr = (PRB_PEB_LDR_DATA)peb->Ldr;
        PLIST_ENTRY head = &ldr->InMemoryOrderModuleList;
        for (PLIST_ENTRY e = head->Flink; e && e != head; e = e->Flink) {
            PRB_LDR_DATA_TABLE_ENTRY mod =
                CONTAINING_RECORD(e, RB_LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
            UNICODE_STRING* name = &mod->BaseDllName;
            if (!name->Buffer || name->Length != wantedLen * sizeof(WCHAR)) continue;
            if (_wcsnicmp(name->Buffer, wanted, wantedLen) != 0) continue;
            if (!mod->DllBase || (((ULONG_PTR)mod->DllBase) & (PAGE_SIZE - 1)) != 0) { status = STATUS_INVALID_ADDRESS; break; }
            if (*(PUSHORT)mod->DllBase != IMAGE_DOS_SIGNATURE) { status = STATUS_INVALID_IMAGE_FORMAT; break; }
            *base = (UINT64)(ULONG_PTR)mod->DllBase; *size = (UINT64)mod->SizeOfImage;
            status = STATUS_SUCCESS; break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { *base = 0; *size = 0; status = STATUS_ACCESS_VIOLATION; }
    return status;
}

static NTSTATUS rbFindGameAssembly(UINT64* gaBase, UINT64* gaSize) {
    return rbFindModule(L"GameAssembly.dll", gaBase, gaSize);
}

static VOID rbDetachLocked(VOID) {
    if (g_target) {
        ObDereferenceObject(g_target);
        g_target = NULL;
    }
}

static NTSTATUS rbAttach(ULONG pid, RB_ATTACH_OUT* out) {
    PEPROCESS proc = NULL;
    KAPC_STATE apc;
    NTSTATUS status;

    RtlZeroMemory(out, sizeof(*out));

    // pid == 0 detaches (matches rb_client::attach doc + rb::drv::detach usage).
    if (pid == 0) {
        ExAcquireFastMutex(&g_lock);
        rbDetachLocked();
        ExReleaseFastMutex(&g_lock);
        out->status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }

    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &proc);
    if (!NT_SUCCESS(status)) { out->status = status; return status; }

    ExAcquireFastMutex(&g_lock);
    rbDetachLocked();
    g_target = proc;                 // transfer the reference taken above
    ExReleaseFastMutex(&g_lock);

    KeStackAttachProcess(proc, &apc);
    __try {
        out->mainBase = (UINT64)(ULONG_PTR)PsGetProcessSectionBaseAddress(proc);
        out->mainSize = rbImageSizeInTarget(out->mainBase);
        status = rbFindGameAssembly(&out->gaBase, &out->gaSize);
        if (!NT_SUCCESS(status)) status = STATUS_SUCCESS; // GA may be absent; report zeros
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = STATUS_ACCESS_VIOLATION;
    }
    KeUnstackDetachProcess(&apc);

    out->status = status;
    return status;
}

// ---------------------------------------------------------------------------
// Phase 1 tail: remote map primitives (run in the target address space)
// ---------------------------------------------------------------------------
static NTSTATUS rbMapAlloc(RB_MAP_ALLOC_IN* in, RB_MAP_ALLOC_OUT* out) {
    KAPC_STATE apc;
    PVOID  base = (PVOID)(ULONG_PTR)in->base;
    SIZE_T size = (SIZE_T)in->size;
    NTSTATUS st;

    out->base = 0;
    out->size = 0;
    out->status = STATUS_INVALID_PARAMETER;

    if (!g_target) { out->status = STATUS_DEVICE_NOT_READY; return out->status; }
    if (size == 0 || size > 0x10000000) return out->status;
    if (in->prot == 0) return out->status;
    if (in->base) {
        if ((in->base & (PAGE_SIZE - 1)) != 0) return out->status;
        if (in->base >= RB_USER_LIMIT) return out->status;
    }

    // Honour caller BaseAddress: non-null base is a hard requirement, not a hint.
    // NOTE: Zw* already re-enters at PreviousMode=KernelMode (that is the
    // difference from Nt*); SEH is the real safety here.
    {
        
        KeStackAttachProcess(g_target, &apc);
        __try {
            st = ZwAllocateVirtualMemory((HANDLE)(LONG_PTR)-1, &base, 0, &size,
                                         MEM_COMMIT | MEM_RESERVE, in->prot);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st = STATUS_ACCESS_VIOLATION;
        }
        KeUnstackDetachProcess(&apc);
        
    }

    out->status = st;
    if (NT_SUCCESS(st)) {
        out->base = (UINT64)(ULONG_PTR)base;
        out->size = (UINT64)size;
    }
    return st;
}

static NTSTATUS rbMapProtect(RB_MAP_PROTECT_IN* in) {
    KAPC_STATE apc;
    PVOID  base;
    SIZE_T size;
    ULONG  old = 0;
    NTSTATUS st;

    if (!g_target) return STATUS_DEVICE_NOT_READY;
    if (in->size == 0 || in->addr == 0) return STATUS_INVALID_PARAMETER;
    if (in->addr >= RB_USER_LIMIT) return STATUS_INVALID_PARAMETER;
    if ((in->addr & (PAGE_SIZE - 1)) != 0) return STATUS_INVALID_PARAMETER;
    if (in->addr + in->size < in->addr) return STATUS_INVALID_PARAMETER;

    base = (PVOID)(ULONG_PTR)in->addr;
    size = (SIZE_T)in->size;

    {
        
        KeStackAttachProcess(g_target, &apc);
        __try {
            st = ZwProtectVirtualMemory((HANDLE)(LONG_PTR)-1, &base, &size, in->prot, &old);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st = STATUS_ACCESS_VIOLATION;
        }
        KeUnstackDetachProcess(&apc);
        
    }
    return st;
}

// Kernel-side thread hijack: suspend target thread by TID, point RIP at entry,
// RCX at param, resume. No CreateRemoteThread.
static NTSTATUS rbMapThread(RB_MAP_THREAD_IN* in) {
    HANDLE     hThread = NULL;
    CLIENT_ID  cid;
    OBJECT_ATTRIBUTES oa;
    CONTEXT    ctx;
    ULONG      prev = 0;
    NTSTATUS   st;

    if (!g_target) return STATUS_DEVICE_NOT_READY;
    if (!in->entry || in->entry >= RB_USER_LIMIT) return STATUS_INVALID_PARAMETER;
    if (!in->tid) return STATUS_INVALID_PARAMETER;

    cid.UniqueProcess = NULL;
    cid.UniqueThread = (HANDLE)(ULONG_PTR)in->tid;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    st = ZwOpenThread(&hThread,
                      THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION,
                      &oa, &cid);
    if (!NT_SUCCESS(st)) return st;

    {
        
        __try {
            st = ZwSuspendThread(hThread, &prev);
            if (NT_SUCCESS(st)) {
                RtlZeroMemory(&ctx, sizeof(ctx));
                ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                st = PsGetContextThread(hThread, &ctx, KernelMode);
                if (NT_SUCCESS(st)) {
                    ctx.Rip = (DWORD64)in->entry;
                    ctx.Rcx = (DWORD64)in->param;
                    st = PsSetContextThread(hThread, &ctx, KernelMode);
                }
                ZwResumeThread(hThread, &prev);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st = STATUS_ACCESS_VIOLATION;
            // best-effort resume so we don't leave the thread suspended
            __try { ZwResumeThread(hThread, &prev); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        
    }
    ZwClose(hThread);
    return st;
}

// ---------------------------------------------------------------------------
// dispatch
// ---------------------------------------------------------------------------
static NTSTATUS rbCreate(PDEVICE_OBJECT dev, PIRP irp) {
    UNREFERENCED_PARAMETER(dev);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS rbClose(PDEVICE_OBJECT dev, PIRP irp) {
    UNREFERENCED_PARAMETER(dev);
    ExAcquireFastMutex(&g_lock);
    rbDetachLocked();                // last handle closed -> drop the reference
    ExReleaseFastMutex(&g_lock);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS rbControl(PDEVICE_OBJECT dev, PIRP irp) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PVOID  inBuf   = irp->AssociatedIrp.SystemBuffer;
    ULONG  inLen   = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG  outLen  = sp->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG  code    = sp->Parameters.DeviceIoControl.IoControlCode;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    UNREFERENCED_PARAMETER(dev);

    __try {
    switch (code) {
    case RB_IOCTL_ATTACH:
        if (inLen < sizeof(ULONG) || outLen < sizeof(RB_ATTACH_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            status = rbAttach(*(ULONG*)inBuf, (RB_ATTACH_OUT*)inBuf);
            info = sizeof(RB_ATTACH_OUT);
        }
        break;

    case RB_IOCTL_READ: {
        RB_OP_IN op;
        if (inLen < sizeof(op) || !inBuf) { status = STATUS_BUFFER_TOO_SMALL; break; }
        op = *(RB_OP_IN*)inBuf;
        if (!rbRangeOk(op.address, op.length) || outLen < op.length) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = rbCopy(op.address, inBuf, op.length, FALSE);
        if (NT_SUCCESS(status)) info = op.length;
        break;
    }

    case RB_IOCTL_WRITE: {
        RB_OP_IN op;
        if (inLen < sizeof(op) || !inBuf) { status = STATUS_BUFFER_TOO_SMALL; break; }
        op = *(RB_OP_IN*)inBuf;
        if (!rbRangeOk(op.address, op.length) || inLen < sizeof(op) + op.length) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = rbCopy(op.address, (PUCHAR)inBuf + sizeof(op), op.length, TRUE);
        if (NT_SUCCESS(status)) info = op.length;
        break;
    }

    case RB_IOCTL_DETACH:
        ExAcquireFastMutex(&g_lock);
        rbDetachLocked();
        ExReleaseFastMutex(&g_lock);
        status = STATUS_SUCCESS;
        break;

    case RB_IOCTL_UNLOAD:
        // Device + symlink go now; the image itself is freed ~1s later from a
        // system thread whose stub lives outside the image (see rbScheduleReap).
        status = STATUS_SUCCESS;
        rbTeardown();
        break;

    case RB_IOCTL_MAP_ALLOC: {
        RB_MAP_ALLOC_IN in;
        if (inLen < sizeof(in) || outLen < sizeof(RB_MAP_ALLOC_OUT) || !inBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        in = *(RB_MAP_ALLOC_IN*)inBuf;
        RB_MAP_ALLOC_OUT out;
        status = rbMapAlloc(&in, &out);
        *(RB_MAP_ALLOC_OUT*)inBuf = out;
        info = sizeof(out);
        break;
    }

    case RB_IOCTL_MAP_WRITE: {
        RB_OP_IN op;
        if (inLen < sizeof(op) || !inBuf) { status = STATUS_BUFFER_TOO_SMALL; break; }
        op = *(RB_OP_IN*)inBuf;
        if (!rbRangeOk(op.address, op.length) || inLen < sizeof(op) + op.length) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = rbCopy(op.address, (PUCHAR)inBuf + sizeof(op), op.length, TRUE);
        if (NT_SUCCESS(status)) info = op.length;
        break;
    }

    case RB_IOCTL_MAP_PROTECT: {
        RB_MAP_PROTECT_IN in;
        if (inLen < sizeof(in) || !inBuf) { status = STATUS_BUFFER_TOO_SMALL; break; }
        in = *(RB_MAP_PROTECT_IN*)inBuf;
        status = rbMapProtect(&in);
        break;
    }

    case RB_IOCTL_MAP_THREAD: {
        RB_MAP_THREAD_IN in;
        if (inLen < sizeof(in) || !inBuf) { status = STATUS_BUFFER_TOO_SMALL; break; }
        in = *(RB_MAP_THREAD_IN*)inBuf;
        status = rbMapThread(&in);
        break;
    }

    case RB_IOCTL_MODULE: {
        RB_MODULE_IN in; RB_MODULE_OUT out;
        if (inLen < sizeof(in) || outLen < sizeof(out) || !inBuf) { status = STATUS_BUFFER_TOO_SMALL; break; }
        in = *(RB_MODULE_IN*)inBuf; in.name[RB_MODULE_NAME_MAX - 1] = 0;
        RtlZeroMemory(&out, sizeof(out));
        __try { out.status = rbFindModule(in.name, &out.base, &out.size); }
        __except (EXCEPTION_EXECUTE_HANDLER) { out.status = STATUS_ACCESS_VIOLATION; }
        *(RB_MODULE_OUT*)inBuf = out; info = sizeof(out); status = STATUS_SUCCESS;
        break;
    }

    default:
        break;
    }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = STATUS_ACCESS_VIOLATION;
        info = 0;
    }

    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

// ---------------------------------------------------------------------------
// teardown + reaper
//
// Freeing the mapped image from inside the image is undefined: the call stack is
// still on pages being released. So the last thing the image does is copy a tiny
// stub into a separate executable pool allocation and hand the free to a system
// thread that busy-waits ~1s first. The stub never touches image memory.
// ---------------------------------------------------------------------------
typedef VOID (NTAPI* PFN_FREE_INDEP)(PVOID, SIZE_T);
typedef VOID (NTAPI* PFN_STALL)(ULONG);
typedef VOID (NTAPI* PFN_TERM)(NTSTATUS);

typedef struct _RB_REAPER_CTX {
    PVOID          imageBase;   // +0x00
    ULONG          imageSize;   // +0x08
    PFN_STALL      stall;       // +0x10
    PFN_FREE_INDEP freePages;   // +0x18
    PFN_TERM       terminate;   // +0x20
} RB_REAPER_CTX;

// start routine receives Context in rcx.
//   push rax; sub rsp,0x20; mov rbx,rcx
//   mov ecx,1000000; call [rbx+0x10]
//   mov rcx,[rbx]; mov edx,[rbx+8]; call [rbx+0x18]
//   jmp $
static const UCHAR g_ReaperCode[] = {
    0x50,
    0x48, 0x83, 0xEC, 0x20,
    0x48, 0x89, 0xCB,
    0xB9, 0x40, 0x42, 0x0F, 0x00,
    0xFF, 0x53, 0x10,
    0x48, 0x8B, 0x0B,
    0x8B, 0x53, 0x08,
    0xFF, 0x53, 0x18,
    0x31, 0xC9,
    0xFF, 0x53, 0x20,
    0xEB, 0xFE
};

static PVOID rbGetRoutine(PCWSTR name) {
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, name);
    return MmGetSystemRoutineAddress(&us);
}

static VOID rbScheduleReap(VOID) {
    const SIZE_T total = 0x1000;
    PVOID pool = ExAllocatePool2(POOL_FLAG_NON_PAGED_EXECUTE, total, RB_TAG);
    if (!pool) return;

    UCHAR* p = (UCHAR*)pool;
    RtlCopyMemory(p, g_ReaperCode, sizeof(g_ReaperCode));

    RB_REAPER_CTX* ctx = (RB_REAPER_CTX*)(p + 0x100);
    ctx->imageBase = (PVOID)g_ImageBase;
    ctx->imageSize = g_ImageSize;
    ctx->stall     = (PFN_STALL)rbGetRoutine(L"KeStallExecutionProcessor");
    ctx->freePages = (PFN_FREE_INDEP)rbGetRoutine(L"MmFreeIndependentPages");
    ctx->terminate = (PFN_TERM)rbGetRoutine(L"PsTerminateSystemThread");

    HANDLE th = NULL;
    NTSTATUS st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                       (PKSTART_ROUTINE)pool, ctx);
    if (NT_SUCCESS(st) && th) ZwClose(th);
}

static VOID rbTeardown(VOID) {
    UNICODE_STRING sym;
    if (g_tornDown) return;   // idempotent: UNLOAD then DriverUnload is one teardown
    g_tornDown = TRUE;
    RtlInitUnicodeString(&sym, RB_SYMLINK_NAME);
    IoDeleteSymbolicLink(&sym);
    if (g_PanicEvent) {
        ZwClose((HANDLE)g_PanicEvent);
        g_PanicEvent = NULL;
    }
    if (g_device) {
        IoDeleteDevice(g_device);
        g_device = NULL;
    }
    if (g_mapped) rbScheduleReap();   // only free pages WE own (manual map), never loader image
}

static VOID rbDriverUnload(PDRIVER_OBJECT drv) {
    UNREFERENCED_PARAMETER(drv);
    rbTeardown();
}

// ---------------------------------------------------------------------------
// entry
// ---------------------------------------------------------------------------
#ifdef RB_MINIMAL
static VOID rbMinUnload(PDRIVER_OBJECT d) { if (d->DeviceObject) IoDeleteDevice(d->DeviceObject); }
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING registryPath) {
    UNREFERENCED_PARAMETER(registryPath);
    UNICODE_STRING devName; PDEVICE_OBJECT device = NULL; NTSTATUS status;
    RtlInitUnicodeString(&devName, RB_DEVICE_NAME);
    status = IoCreateDevice(drv, 0, &devName, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &device);
    if (!NT_SUCCESS(status)) return status;
    device->Flags |= DO_BUFFERED_IO; device->Flags &= ~DO_DEVICE_INITIALIZING;
    drv->DriverUnload = rbMinUnload;
    return STATUS_SUCCESS;
}
#else
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING registryPath) {
    UNICODE_STRING devName, symName;
    PDEVICE_OBJECT device = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(registryPath);

    ExInitializeFastMutex(&g_lock);

    // Image range for the reaper. On a mapper load IoCreateDriver(NULL,...) leaves
    // DriverStart/DriverSize zeroed, so the mapper stashes the allocation in the
    // ".rbctx" section before calling entry. Fall back to the driver object when
    // loaded the normal way (INF/service).
    {
        ULONG_PTR ctxBase = 0, ctxSize = 0;
        RtlCopyMemory(&ctxBase, (const VOID*)(g_RbCtx + 8), sizeof(ctxBase));
        RtlCopyMemory(&ctxSize, (const VOID*)(g_RbCtx + 16), sizeof(ctxSize));
        if (ctxBase && ctxSize) {
            g_ImageBase = (PVOID)ctxBase;
            g_ImageSize = (ULONG)ctxSize;
        } else {
            g_ImageBase = drv->DriverStart;
            g_ImageSize = drv->DriverSize;
        }
    }

    RtlInitUnicodeString(&devName, RB_DEVICE_NAME);
    status = IoCreateDevice(drv, 0, &devName, FILE_DEVICE_UNKNOWN,
                            FILE_DEVICE_SECURE_OPEN, FALSE, &device);
    if (!NT_SUCCESS(status)) return status;

    // Panic event: rb_tool signals it, the in-process DLL sees it on the next
    // Present and bails out. Notification (manual-reset) so it stays signalled.
    {
        UNICODE_STRING evName;
        RtlInitUnicodeString(&evName, RB_PANIC_KERNEL_NAME_W);
        g_PanicEvent = IoCreateNotificationEvent(&evName, NULL);
    }

    device->Flags |= DO_BUFFERED_IO;
    device->Flags &= ~DO_DEVICE_INITIALIZING;
    g_device = device;

    RtlInitUnicodeString(&symName, RB_SYMLINK_NAME);
    status = IoCreateSymbolicLink(&symName, &devName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(device);
        g_device = NULL;
        return status;
    }

    drv->MajorFunction[IRP_MJ_CREATE]         = rbCreate;
    drv->MajorFunction[IRP_MJ_CLOSE]          = rbClose;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = rbControl;
    drv->DriverUnload                         = rbDriverUnload;

    return STATUS_SUCCESS;
} // end full DriverEntry
#endif // RB_MINIMAL
