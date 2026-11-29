// rb_names.h - per-build device/symlink/pool-tag names.
//
// A fixed "\Device\RbDrv" is a literal an anti-cheat can grep for in the object
// namespace, in section objects, and in the pool tag stream. These names are
// derived from a build seed so they differ per build. Regenerate with
//   powershell -File driver\gen_names.ps1 -Seed <n>
// which rewrites this file. rb_drv.cpp (the mapped payload) and rb_client.hpp
// (the usermode transport) both include this header, so they can never drift.
//
// The seed is not secret. Its job is to make the names unstable across builds,
// not to hide them.

#pragma once

#define RB_BUILD_SEED 0x6B3162u

// Device object base name (no path). Chosen to sit in the Filesystem/Filter
// neighbourhood rather than advertise a cheat.
#define RB_DEVICE_NAME_W  L"\\Device\\CntmMgr"
#define RB_SYMLINK_NAME_W L"\\DosDevices\\CntmMgr"
#define RB_WIN32_PATH_W   L"\\\\.\\CntmMgr"

// Pool tag. 'NtFs' is taken by ntfs.sys; this reads like a filter/manager tag.
#define RB_POOL_TAG_CHARS 'mngC'

// Named panic event. rb_tool signals it; the in-process DLL polls it on Present.
#define RB_PANIC_EVENT_W L"Global\\CntmMgr_panic"

// Same event, but in the kernel object namespace path IoCreateNotificationEvent
// wants. "Global\\X" is \BaseNamedObjects\X.
#define RB_PANIC_KERNEL_NAME_W L"\\BaseNamedObjects\\CntmMgr_panic"

// ANSI forms for narrow code paths.
#define RB_DEVICE_NAME_A  "\\Device\\CntmMgr"
#define RB_SYMLINK_NAME_A "\\DosDevices\\CntmMgr"
