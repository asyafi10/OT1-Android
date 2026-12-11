# Octopath Traveler (1) - bring-up notes

Scaffold copied from games/octopath2. Title ID 010057D006492000 (BASE; US dump). The update is 010057D006492800 (UPDATE 1.0.5). Nintendo Switch version, not the Switch 2 version.
In the launcher pick the base .nsp, the update .nsp and prod.keys together (the file picker allows several files).

## Known TODOs (in the order they will probably show up)
1. Import (`import/octopath1_shaders.cpp`): the UE4 pak is looked up as `<Project>/Content/Paks/*.pak` (OT1: Kingship/Content/Paks/
   Kingship-Switch.pak, UE4 Pak **v4**). v4 and v11 indexes are read. Every import writes `pak_index.txt` (all files in the pak)
   into the data folder and logs a summary (tag `octopath1import`: entry counts per group/extension, shader scan counters).
   If no shader block is found the error message carries the counters; send it together with pak_index.txt.
2. `game.cpp`: `system_resource_size` is 0 (matches the OT1 NPDM, per the Peanuts Native notes) and `main_build_id` is null
   (any build accepted). The importer logs the real build ID of `main`; the 1.0.5 value reported by Peanuts Native is
   67DACC049CEEE858... Pin it here only after the log shows the same value (a wrong value stops the game at startup).
3. `runtime/src/nvn/*`: many fixes are gated on `game::kInfo.id == "octopath2"`. They are OFF for octopath1 on
   purpose. Turn them on one by one, testing each alone.
4. Launcher (`Launcher.java`): `KNOWN_BUILDS` is empty (any build accepted).
5. Android package is `io.github.octopath1recomp` and the data folder is `Internal storage/Octopath Traveler/`,
   so it installs next to the Octopath 2 build without sharing files.

Bring your own legally dumped game and prod.keys. Never commit game files or keys.

## Base + update
The launcher now lets you select the base .nsp and the update .nsp together (plus prod.keys separately). Files whose
name contains "update" are placed after the base. The importer and the runtime open all of them as one image
(runtime: NX_GAME_FD / NX_GAME_FD2 ...), so the patched RomFS/ExeFS of update 1.0.5 is what is read.

## Findings so far (first successful pak read)
- Pak: Kingship/Content/Paks/Kingship-Switch.pak, version 4, 103,018 entries (zlib, 64 KB blocks), 22,711 .uexp candidates
  read without errors (7.5 GB, ~20 s). Shader files: `Engine/GlobalShaderCache-GLSL_SWITCH.bin` (3.3 MB) is the only
  obvious one; materials keep their shaders inside the cooked .uexp files.
- No `LSLG` (OT2 format) and no raw GLSLC control blocks were found in the candidates, so OT1 stores shader code
  differently (UE4.18). The importer now also tries to inflate every zlib stream inside the candidates and writes
  `pak_probe.txt` (head bytes and strings of the global shader cache) next to `pak_index.txt`.
- main build id seen by the importer (base + update 1.0.5 opened together): 0D8A6A8804A6654C. Do not pin
  `main_build_id` to the 67DACC... value quoted by Peanuts Native; it is not the same kind of ID.

## First start (runtime) on the phone
- Prepare finished and the game started: main and sdk load, nn::init::Start runs, nninitStartup sets the 3.2 GB heap.
- Crash while running the `sdk` module initializer: SDK 3.5.1's `sdk` has DT_INIT at +0x24 (symbol `_init`), while the
  runtime assumed +0x30 (SDK 9/16), which skipped the function's prologue. The runtime now reads DT_INIT from .dynamic.
- Not loaded yet: `subsdk0` (the movie module, `movie::Decoder` is the one unresolved import of `main`).

## Second start (after the DT_INIT fix)
- sdk and main DT_INIT are at +0x24 (log: "sdk DT_INIT at +24"), constructors run, UE4 starts: reads Kingship-Switch.pak, configs,
  creates the task graph threads, then `nvnDeviceInitialize` (first call from main+1e87238).
- "nvn: format table not found": the NVN format table is searched in the driver for the entry layout of newer SDKs; NVN API 53
  (SDK 3.5.1) needs its own layout, so every texture format is taken as 1x1/4 bytes for now. TODO once the crash is cured.
- Crash with pc=0 right after, from an HLE'd NVN proc (lr = the host-to-guest return stub 0x4400100270; guest caller main+1e90c4c):
  most likely a driver proc that SDK 3.5.1's NVN does not have was called through a null pointer. The runtime now logs the
  missing proc names ("nvn: this SDK's driver has no proc ...") and no longer calls them. Set NX_NVN_REAL=1 in config.txt to
  list every proc's driver address in nvn_trace.txt ("# real <name> = 0" means missing).

## Third start (NVN proc check)
- With NX_NVN_REAL=1 the trace lists 462 driver procs; the only one OT1's NVN API 53 does not have is
  `nvnTextureBuilderGetPackagedTextureLayout` (the runtime now answers 0 for it; textures are not packaged in UE4.18).
- Next crash: a memcpy of 0x1e0 bytes (guest main+c6a404 -> sdk memcpy) to 0x511498ba80, an address outside the 4 GB
  reserve (heap starts at 0x5000000000), from the render/RHI thread right after the first textures were created while every
  texture format was taken as 1x1/4 bytes. Wrong sizes are the prime suspect; the format table is now also searched
  generically (run of the 14 ASTC block sizes, any entry size; checked on synthetic tables only).

