# Octopath Traveler (1) - bring-up notes

Scaffold copied from games/octopath2. Title ID 010057D006492000 (BASE; US dump). The update is 010057D006492800 (UPDATE 1.0.5). Nintendo Switch version, not the Switch 2 version.
In the launcher pick the base .nsp, the update .nsp and prod.keys together (the file picker allows several files).

## Known TODOs (in the order they will probably show up)
1. Import (`import/octopath1_shaders.cpp`): the UE4 pak is looked up as `<Project>/Content/Paks/*.pak`. The reader only
   understands UE4 Pak **v11**; if OT1's pak is another version the import stops with a message that names the
   version and lists the paks it found. Send that message to whoever works on the importer.
2. `game.cpp`: `system_resource_size` (main.npdm META +0x14) is 0 and `main_build_id` is null (any build accepted).
   Fill both in from your own dump once known.
3. `runtime/src/nvn/*`: many fixes are gated on `game::kInfo.id == "octopath2"`. They are OFF for octopath1 on
   purpose. Turn them on one by one, testing each alone.
4. Launcher (`Launcher.java`): `KNOWN_BUILDS` is empty (any build accepted).
5. Android package is `io.github.octopath1recomp` and the data folder is `Internal storage/Octopath Traveler/`,
   so it installs next to the Octopath 2 build without sharing files.

Bring your own legally dumped game and prod.keys. Never commit game files or keys.
