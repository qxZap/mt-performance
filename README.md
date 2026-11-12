# Performance

More frames on Motor Town's main map (Jeju), where the game thread is the limit, not the GPU.

Jeju keeps about 640 vehicles alive across the island: dealer displays, parked world cars and traffic. Each one ticks
about 20 components: wheels, mirrors and their scene captures, engine, gearbox, widgets. On an RTX 4080 Super the
game thread sat at ~100% while the GPU idled at 35%. Graphics settings cannot help there. This plugin cuts the work
the player never sees.

## What it does (each switch in `plugins\performance.ini`, 1 on / 0 off)

| switch | what | measured on Jeju |
|---|---|---|
| `LeanWorld` | master for everything below | +12..+32% all together |
| `Mirrors` | mirror cameras off on cars nobody drives | +12% |
| `ParkedEngines` | engine and gearbox paused on parked cars (no driver, under 0.5 m/s) | part of +14..18% |
| `ParkedWheels` | parked cars' wheels off beyond `ParkedWheelsMeters` (150); 2 = all parked; `WheelsSinkCm` guard | +5.5% |
| `ParkedCars` | parked cars' own update off | +5.9% |
| `FarCarsAsleep` | parked cars over `FarMeters` (1000) fully asleep | +5.5% |
| `FarLogic` | anything else that ticks, over `FarLogicMeters` (300), at 2 updates a second | +9..+18% |
| `SlowWidgets` / `SlowMarkers` | world widgets 4/s, markers and spawners 1/s | +6.5% / +4.3% |
| `DespawnTimers` | despawn timers once a second | |
| `GCSeconds` | garbage collection every 600 s instead of every minute: the 200-400 ms hitches every 1-2 min go away | 4 frames over 100 ms in 17 min, against 9-20 per 5 min |

The cars you and other players drive are never touched. Ctrl+F7 switches it all off and on and logs the fps of each
state, as an A/B test.

What did not help, so you don't have to try it: graphics settings, network traffic, moving AI traffic, splitting the
map's cells, tick batching (a crash risk too).

Known: a parked car with its wheels off can look slightly sunk; that is what `ParkedWheelsMeters` keeps out of sight.

## Install

Needs [Plugin Loader](https://github.com/qxZap/mt-plugin-loader) (`version.dll`) in
`MotorTown\Binaries\Win64\`. Put `mt_plugin_Performance.dll` in `MotorTown\Binaries\Win64\plugins\`.
`[General] Disabled=1` turns it off.

## Build

`build.bat` (MSVC 2022, x64) writes `out\mt_plugin_Performance.dll`.
