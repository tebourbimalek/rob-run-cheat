# RobRun — robrun

C++20, x64, Release, Windows. Unity IL2CPP **internal** manual-mapped cheat (not external RPM).

## Build

```
cmake -A x64 -S . -B build
cmake --build build --config Release
```

## Offset refresh — chain links

```
build\Release\rb_map.exe <dll> [exe-name]
```

ROB RUN up. Module-relative offsets/RVAs come from deps/dump.cs
(Unity IL2CPP, BattleEntitiesModel/il2cpp_class_from_name, SkinnedMeshRenderer)
into `rob_run_internal/offsets.hpp`. Class markers are runtime-resolved;
there is no GWorld/OwningGameInstance/PersistentLevel UE chain.

## Sens / radius / distance calibration

```
build\Release\rb_map.exe rob_run_internal.dll "ROB RUN.exe"
```

ROB RUN up. Hold VK_XBUTTON1 while watching `targets / targets-in-fov` —
adjust `Cfg.fovPx`, `Cfg.sens`, `Cfg.smooth`, `Cfg.headOffset`, in `rob_run_internal/features.hpp`
`Cfg.maxDist`.
