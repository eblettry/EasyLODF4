EasyLODF4 1.2 - the Fallout 4 version of EasyLod: terrain, object and grass LOD from your own load order, for Vortex
===============================================================================================================================

How to use it
  Double-click EasyLODF4.exe: a window opens. Tick what to build, set the grass sliders,
  press Build LOD, and install the .zip it makes in Vortex (drag it onto the Mods page) with
  priority over other LOD mods. Your choices are kept in EasyLODF4.ini next to the program.
  The test choice at the bottom makes a "canary" build that draws one part bright pink, to
  check it shows in game. The .bat files and command-line options still work as before.

  Object texture sheet: the textures of distant objects are packed into a few
  shared sheets (textures\terrain\<world>\objects\easylodf4_objects*.dds), as the game's own
  LOD and DynDOLOD do: fewer draw calls and less video memory, so smoother frame rate. The
  setting is the largest size a texture is kept at: 256 (as the game's own LOD), 512 (default,
  sharper) or 1024; Off gives each object its own full-size textures, as before. Textures that
  repeat across a model (walls, cliffs) keep their own texture either way.

  Large object detail: how much of a large object's shape the generated LOD
  keeps. Normal, High (default), Ultra or Maximum. Ultra also rebuilds the nearest LOD of big
  objects that come with the game's own (often crude) LOD models - skyscrapers, the Prydwen,
  large rocks, houses - from their full models; Maximum does it for the two nearest levels and
  smaller objects too. Higher steps make bigger files and cost frame rate in the distance.
  Generated LOD also keeps textures sharp now: simplifying no longer smears them.

  Grass sliders:
    Density    how close together the grass cards are (Normal: one every 256 units).
    Thickness  how many tufts each card is filled with (for thick grass mods, go higher).
    Height     draws the grass taller than its models.
    Grass carpet: flat patches of grass seen from above, laid on the ground where
    grass grows thickly, so dense grass reads as a continuous mat in the distance and not as
    cards with bare ground between them.
    Include rubble and debris kinds: some "grass" in the game is rubble, rock shards or
    planks; as distant cards those look like little walls, so they are left out by default.
  Denser, thicker grass makes bigger files and costs frame rate in the distance.

What it does
  Reads your Fallout 4 installation the way the game does (Vortex deploys mods into Data, so
  that is what it sees): your active plugins from plugins.txt, loose files and BA2 archives.
  For every worldspace with distant LOD it builds:
    - terrain LOD meshes, from the final landscape heights of your load order;
    - object LOD: distant buildings, rocks, trees, bridges... from every placed
      object whose base names LOD models, static collections included, using the LOD models
      and materials your load order has (mods that add LOD models to their objects count).
    - generated LOD: large objects no mod gives a LOD model (cliffs, rock piles,
      houses, electrical towers, unique buildings...) get one made by simplifying their full
      model. Trees, plants, water, effects and small objects are left out. Turn it off with
      the "LOD for large objects" box if frame rate suffers.
    - your save: it reads the newest save in Documents\My Games\Fallout4\Saves,
      only to see which quest-switched objects are there in your game (the Prydwen, where the
      Constitution is...) and what you scrapped, and builds LOD to match. Rebuild after big
      quest events. EasyLODF4.exe --save "path\to\save.fos" picks another save;
      --no-save reads none. Saves are only read, never changed.
    - your settlements: what you built in workshop mode is in your save too:
      walls, floors, roofs and other pieces get generated LOD models, so your settlements show
      from a distance. Crops, furniture, lights and small clutter are left out. Rebuild after
      building more. --no-settlements leaves them out. "Canary test (pink settlements).bat"
      draws only them pink, to check.
    - grass: distant grass billboards in the nearest LOD level, where your
      landscape textures grow grass, following the game's own grass rules (which grass each
      texture grows, slope, water, density) from your load order, so grass mods count. Each
      card shows a patch of that grass, drawn from its own model and texture into
      textures\terrain\<world>\objects\easylodf4_grass.dds. --no-grass leaves it out.
      "Canary test (pink grass).bat" draws only the grass pink, to check.
  It never changes anything in your game folder: it only writes its own output folder.


    - colours as the game shows them: material swaps (red pipes, the painted Corvega
      smokestack, blue-metal skyscrapers...) and palette-coloured materials (bricks) are
      baked into the LOD textures.

  Not included yet: terrain LOD textures from your landscape texture mods (distant terrain
  keeps the game's own), and hiding object parts that are under the ground.

  Big builds: Maximum detail with the 1024 texture sheet makes several GB of output and can
  cost frame rate in the distance; High with the 512 sheet is a good start. If Vortex refuses
  a very large zip, zip the contents of the "EasyLODF4 Output" folder with 7-Zip and install
  that instead.

  Object LOD replaces the object LOD of other mods (BNS Trees ships its own): give this mod
  priority over them. Trees and other objects those mods give LOD models to are still built,
  as long as the mod stays installed.

How to use
  1. Put this folder anywhere (e.g. Documents\EasyLODF4) - not inside Fallout 4\Data.
  2. Double-click EasyLODF4.exe. It finds Fallout 4 through the registry / Steam and reads
     %LOCALAPPDATA%\Fallout4\plugins.txt. A run takes from about half a minute to a few minutes.
     Windows may warn about an unrecognised app (the program is not signed): "More info" ->
     "Run anyway".
  3. It writes, next to the program:
       EasyLODF4 Output.zip   <- drag this onto Vortex's Mods page, install and enable it
       EasyLODF4 Output\      (the same files, unzipped)
       EasyLODF4 Output.log   (what it read and did - send this if something looks wrong)
  4. Give the mod priority over other mods that ship LOD meshes (meshes\terrain\...).
  Rerun and reinstall after changing mods that edit landscape or place objects.
  Only terrain, or only objects: EasyLODF4.exe --no-objects  /  --no-terrain

Updating (only what changed)
  A rebuild redoes only what changed since the last build of the same folder with the same
  settings: new settlement builds, scrapping, quest progress, a mod added or updated. The
  rest is kept as it is, so an update after a play session takes seconds to a minute instead
  of a full build. What was built is remembered in "EasyLODF4 Cache" next to the program.
  Easiest with Vortex: after installing the zip once, put the installed mod's folder in
  "Update the installed mod's folder" (Browse..., then pick the EasyLODF4 mod in Vortex's
  staging folder: in Vortex, right-click the mod -> Open in File Manager). Later builds then
  update that folder in place, with no zip to install again. Changed files show up in game
  right away with Vortex's default (hardlink) deployment; when the log says files were added
  or removed, press Deploy in Vortex once.
  Changing a setting (detail, sheet size, grass) or the program version rebuilds everything.
  "Rebuild all" (or --full) ignores what was built before.

Updating while you play (F4SE plugin)
  Needs F4SE (original game, next-gen or Anniversary: the same plugin works on all three).
  1. Set "Update the installed mod's folder" as above and tick "Also update it in the
     background while playing", then press Build LOD once.
  2. The build puts F4SE\Plugins\EasyLODF4.dll and EasyLODF4.ini into the mod: press Deploy
     in Vortex once.
  From then on, when the game starts (to pick up load order changes) and after you save
  (settlement building, scrapping, quest progress), the plugin runs an update in the
  background: at below-normal priority, on half the cores, at most once every 3 minutes.
  An update is held next to the mod's folder ("<mod folder>.easylodf4-pending") and copied
  into the mod when the game starts, before any world is loaded. The game keeps the LOD it
  loaded for the whole session (reloading a save does not reread it), so new LOD shows the
  next time you start the game. New files (not just
  changed ones) need one Deploy in Vortex; the plugin's log says when.
  Do not build from the window into the installed mod while the game runs (the window refuses):
  the game crashes if a LOD file it is loading gets rewritten.
  It touches no game code or memory; it only starts EasyLODF4.exe. Keep EasyLODF4.exe where it
  was when you built (the plugin remembers its path). What it did:
  Documents\My Games\Fallout4\F4SE\EasyLODF4.log; each update's own log is
  "EasyLODF4 Output.log" next to EasyLODF4.exe. Settings (UpdateOnStart, UpdateOnSave,
  MinutesBetweenUpdates) are in Data\F4SE\Plugins\EasyLODF4.ini.
  To stop it: untick the option and build once (or disable the mod's plugin file).

Checking that the game uses the output (canary test)
  To check that the game really draws EasyLODF4's tiles:
  1. Double-click "Canary test (pink LOD).bat". It writes "EasyLODF4 Canary.zip".
  2. Install that zip in Vortex like the normal output, deploy, and let it win any conflicts.
     (Disable the normal EasyLODF4 output while testing, or give the canary priority over it.)
  3. In game, distant terrain AND distant objects (buildings, rocks, trees) should be bright
     pink everywhere: the Commonwealth, Far Harbor, Nuka-World and any mod worldspace in the log.
     Nearby (loaded) ground and objects stay normal.
  4. Remove the canary mod afterwards and re-enable the normal output.
  No pink anywhere: Vortex did not deploy it, or another mod overrides meshes\terrain.

Seeing what generated LOD adds
  "Canary test (pink generated LOD).bat" makes a normal build ("EasyLODF4 Canary Generated.zip")
  in which only the generated LOD models are bright pink. Install it instead of the normal output
  to see which distant objects are new; remove it afterwards.

If Fallout 4 is not found (GOG, Game Pass, other drive), run it from a command prompt (with "start /wait", so the prompt waits for it):
  start /wait EasyLODF4.exe --game "D:\Games\Fallout 4"
  start /wait EasyLODF4.exe --help     lists all options (--plugins, --out, --world Commonwealth, ...)

Uninstall: disable or remove the mod in Vortex. Nothing else was changed.

Reporting a problem: open an issue at https://github.com/eblettry/EasyLODF4/issues with
  "EasyLODF4 Output.log" (next to the program) attached, and a screenshot if it is visual.

Credits
  EasyLODF4 is the Fallout 4 version of EasyLod (lodlite) by YoucefNabil, and like it is
  licensed under the GPL-3.0. Texture decoding uses bcdec by Sergii Kudlai (MIT / Unlicense).
