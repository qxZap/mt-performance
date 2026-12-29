# Performance Town

(Was MT Performance until 2026-12-18: delete an old `mt_plugin_Performance.dll`; `performance.ini` moves to `performance_town.ini` by itself.)

More frames on Motor Town's main map (Jeju), where the game thread is the limit, not the GPU.

For game version 0.7.21. Needs Plugin Loader 1.2 or later. It changes nothing in your save and adds no game data.

Jeju keeps about 640 vehicles alive across the island: dealer displays, parked world cars and traffic. Each one ticks
about 20 components: wheels, mirrors and their scene captures, engine, gearbox, widgets. On an RTX 4080 Super the
game thread sat at ~100% while the GPU idled at 35%. Graphics settings cannot help there. This plugin cuts the work
the player never sees.

## What it does (each switch in `plugins\performance_town.ini`, 1 on / 0 off; defaults shown)

City fps on Jeju over the fortnight of work (same save, same spot): 36-50 -> ~96-100.

| switch | default | what | measured on Jeju |
|---|---|---|---|
| `Governor` / `MinScreenPercentage` | 1 / 70 | below `TargetFPS` (0 = your monitor's refresh rate, at most 144) it lowers render resolution, then grass and fog, and raises them back when there is room; never shadows. Resolution never goes under `MinScreenPercentage`. The view distance is left to the game's own menu. `Governor=0` keeps grass and fog as you set them, but the resolution may still drop; add `MinScreenPercentage=100` to stop that too | |
| `Lighting` | 0 | screen-space lighting and reflections instead of Lumen, if your graphics settings use Lumen; shadows stay the game's. Off by default: reflections then only show what is on screen, garages and tunnels can look different | not measured |
| `LeanWorld` | 1 | master for the world savings below | |
| `Mirrors` | 1 | mirror cameras off on cars nobody drives | +12% |
| `OwnMirrors` / `OwnMirrorsHz` | 1 / 30 | your own car's mirror cameras at 30 Hz | |
| `FarLogic` / `FarLogicMeters` | 1 / 300 | anything else that ticks, beyond 300 m, at 2 updates a second | +9..+18% |
| `SlowWidgets` / `SlowMarkers` | 1 / 1 | world widgets 4/s, markers and spawners 1/s | +6.5% / +4.3% |
| `SlowCarMods` | 1 | per-car mod Blueprints (e.g. AusV's turbo tuner) every 5 s on cars no player is in | 59 -> 75 fps with AusV Tuning |
| `DespawnTimers` | 1 | despawn timers once a second | |
| `GCSeconds` | 600 | garbage collection every 600 s instead of every minute: no more 200-400 ms hitches every 1-2 min | |
| `MinimapRoadCull` | 1 | the minimap stops drawing the roads outside its view (it drew all 632 every frame) | +7.5% |
| `MinimapNodeSkip` | 1 | skips the minimap's 36k-node road-graph walk when it would draw nothing | +3-4% |
| `MinimapHalfRate` | 0 | the minimap's map icons update every other frame | +1.8% |
| `EngineParallel` | 1 | the engine's own batched ticks and parallel animation update | +2-4% |
| `CargoSeconds` | 0.5 | loaded cargo updates twice a second instead of every frame | 100 containers on a ship: 41 -> 74 fps |
| `CargoPlaceSkip` | 1 | loading a container no longer re-places, re-attaches and rebuilds the physics of every container already loaded; only the new one is placed | the long freezes while filling a ship are gone; filling 330 still slows down towards the end |
| `CargoFillMs` | 4 | the Fill Up menu's "how many fit" check may use 4 ms of a frame, instead of a fixed number of tries (0 = the game's way) | |
| `CargoStackSkip` | 1 | stacking the next container starts where the last one ended, with the same result | no gain on the ship we measured |
| `StartCvars` | see below | game settings applied once a world has loaded: `name=value;name=value` | |
| `OpenJoin` | 1 | join servers that don't have the same mods as you, see Multiplayer | |
| `DashboardHz` | 30 | the dashboard of the vehicle you drive updates 30 times a second | ship dashboard 1.17 -> 0.42 ms |
| `TrafficLOD4Meters` | 120 | traffic from 120 m (game: 200 m) moves the way the game already moves far traffic | 86 -> 100 fps standing in a busy area |
| `NoIdleSmoke` | 1 | vehicles nobody drives (parked, strapped on a deck or trailer, on the ferry, towed) make no tire smoke or surface dust | |
| `ParkedEngines` / `ParkedWheels` / `ParkedCars` / `FarCarsAsleep` | 0 | pause parts of parked cars | +5..+18% each, but off: a car woken from it could misbehave |
| `AutoCensus` / `Symbols` | 0 | developer logs (object census every 5 min, symbol dump) | |
| `HitchProfile` / `HitchMs` / `ProfileFocus` | 0 / 40 / - | developer: samples the game thread on frames over 40 ms and logs the heaviest call path (`ProfileFocus`: exe offsets to break down) | |

`StartCvars` starts as `mh.delivery.fillLoadIntervalSeconds=0.1;mh.delivery.fillLoadCountProbesPerFrame=20`: the pace of
unloading a ship, and the fallback for the fit check when `CargoFillMs` is off.

The cars you and other players drive are never touched, and parked cars are no longer paused by default. Ctrl+Delete switches it all off and on and logs the fps of each
state, as an A/B test.

## Filling a big ship

Loading hundreds of containers used to freeze the game for up to 25 seconds at a time. On a container ship with 20 ft
containers the worst frame while loading is now about 0.2 s. Past roughly 200 containers it still slows down: we saw
8-12 fps for about half a minute, then normal again once loading ended.

## Multiplayer

Each player installs it for themselves. On a server without the same mods as you, you can join, drive around and swim.
Deliveries may be refused there, and modded vehicles and items won't work, because the server doesn't know them.

## If something goes wrong

- Press Ctrl+Delete to switch it off and on, and compare.
- Set `[General] Disabled=1` in `performance_town.ini` to start without it.
- `[General] Logging=1` in `mt_loader.ini` turns on the log in `plugins\logs\PerformanceTown\`. The code patches each log
  a line saying they are on, or off and why. After a game update, a patch that no longer recognises the game's code
  stays off and the rest carries on.
- The ini is created on first launch and keeps your values. A changed default only reaches you if you delete its line.

## What did not help

What did not help, so you don't have to try it: graphics settings (the game thread is the limit), network traffic,
moving AI traffic, splitting the map's cells, Slate invalidation, most tick-manager cvars.

## Install

Needs [Plugin Loader](https://github.com/qxZap/mt-plugin-loader) (`version.dll`) in
`MotorTown\Binaries\Win64\`. Put `mt_plugin_PerformanceTown.dll` in `MotorTown\Binaries\Win64\plugins\`.
`[General] Disabled=1` turns it off.

## Build

`build.bat` (MSVC 2022, x64) writes `out\mt_plugin_PerformanceTown.dll`.
