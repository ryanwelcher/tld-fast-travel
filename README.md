# tld-addon-host

A small addon host for The Long Dark on macOS (Apple Silicon, Steam build).

MelonLoader cannot load mods on the Mac build yet, because Cpp2IL fails to read the Mac `GameAssembly.dylib`. That is reported as [MelonLoader issue 1259](https://github.com/LavaGang/MelonLoader/issues/1259). This host skips generated bindings and talks to the game through the IL2CPP API the game already exports.

## How it works

- `launch.sh` starts the game with `libtldhost.dylib` inserted. No game files are changed.
- The host wraps `il2cpp_runtime_invoke` to get one tick per frame on the main thread.
- Each dylib in `AddonHost/addons/` is loaded once the game loop is running.
- Addons reach game code by name through the `TldHost` table in `host/tld_host.h`.

## Build and install

```sh
make install     # builds, copies to <game>/AddonHost
make run         # install, then start the game from the terminal
make uninstall   # removes <game>/AddonHost
```

Steam must be running when the game starts, or the game stops with error -998.

### Reloading an addon while the game runs

Run `make install` with the game open. About a second later the host sees the changed addon file and loads the new build; `host.log` says `reloaded`. You do not need to quit the game.

- The addon starts again from its files, so anything it held only in memory is reset. A trip that is in progress is dropped.
- An addon can export `void tld_addon_unload(void)` to tidy up before the new build takes over.
- A change to the host itself (`host/`) still needs the game restarted.

To use it from Steam, set the game's Launch Options to the line `make install` prints.

The log is `AddonHost/logs/host.log`.

## Fast travel addon

Travel between your hubs, one in each region, for a price.

### Setting a hub

1. Go inside the place you want as the region's hub.
2. Open the space bar menu. In the Navigation ring, choose **Set hub here**.

The hub is set at once, and the **Fast Travel > Locations** page opens to show it. The entry only appears inside a place that is not already the hub. You can also set a hub from the page itself: choose **Fast travel**, then press the **Set Hub** button or `]` once.

Any interior can be a hub. It does not need a bed.

A region has one hub. To move it, do the same from inside the new place. A hub can only be moved once every 10 game days, so choose with care.

Set the wrong place? For 2 game hours after setting a hub you can undo it. Stay inside it and choose **Undo hub** in the Navigation ring, or open the page, choose its region and press **Undo Hub**. The hub it replaced, if there was one, comes back.

### Making a trip

1. Stand inside one of your hubs and open the **Fast travel** page the same way.
2. The page lists the regions. Each one shows its hub, or `No hub set`.
3. Choose a region. The text under the heading gives the trip: hours, and the food, water and cost item it needs.
4. Press the **Travel** button or `]`. The Journal closes and the **Travel pack** opens. This is the game's container screen with an empty pack.
5. Move in the food, the water and the cost item. The line where a container's weight normally shows gives a running tally: `PACK: FOOD 450/600  WATER 0.5/0.8 L  Cured Gut 1/1  ] = GO`.
6. When everything is in, press `]`. If something is short, the line says what is still needed and the trip does not start.

Closing the pack any other way cancels the trip and returns everything.

### Rules

- **Hubs:** one per region, chosen by you, set from inside the place.
- **Moving a hub:** allowed once every 10 game days for each region.
- **Travel:** only from inside a hub, and only to another region's hub. Getting around inside a region is still on foot.
- **Fit to travel:** a trip stands in for a walk, so what would stop the walk stops the trip. You cannot travel while:
  - carrying more than you can walk with (overburdened)
  - exhausted
  - bleeding, or with a sprain, broken ribs, burns or an untreated infection
  - hauling a travois, a carcass or a body
  - ill: food poisoning, dysentery, hypothermia, intestinal parasites or an infection

  The page says which one is stopping you.
- **One trip a day:** after a trip you wait 24 game hours before the next one. The page says how long is left.
- **Cost:** one Cured Gut per trip, plus all the food and water the trip needs. The trip does not start until the pack holds all three.
- **Supplies:** only what the trip needs is used. A food item can be part eaten. Everything else goes back to your inventory.
- **Time:** two game hours for each region crossed. A transition zone counts as half a region.
- **Your body:** the time passes and drains you as normal, then the packed supplies give back what they covered, so a trip leaves hunger and thirst about where they started.

A trip saves and loads the way a door does, so interiors keep their own contents.

### Names of places

Many interiors only have a generic name in the game, such as "Cabin". `AddonHost/addons/fast-travel-places.tsv` gives the well-known ones their proper names. It has one place a line, in three columns separated by tabs:

1. The region's outdoor scene, such as `LakeRegion`.
2. How the place is recognised: its scene name, its save name, or `name:` followed by the name the game shows for it.
3. The name shown on the Fast Travel page.

With `hubs=0` this file is also the list of places you can travel between: each is discovered by walking in, and needs a bed or bedroll to travel to.

### What is read from your save

Before each launch, `import_saves.py` reads your save files and lists the interiors you have already been in, with the beds and bedrolls in each. With hubs this only matters for `hubs=0`.

### Settings

`AddonHost/addons/fast-travel.cfg`:

| Setting | Default | Meaning |
| --- | --- | --- |
| `cost_item` | `GEAR_GutDried` | The game's internal name of the item paid per trip |
| `cost_count` | `1` | How many. `0` means no item cost |
| `cost_name` | none | What the item is called on screen |
| `metres_per_hour` | `500` | Travel pace. Lower means longer, costlier trips |
| `min_hours` | `0.25` | Shortest time any trip takes, in game hours |
| `hours_per_region` | `2` | Game hours for each region crossed |
| `hubs` | `1` | `1`: you choose one hub in each region. `0`: the fixed list of places decides |
| `hub_cooldown_days` | `10` | Game days before a region's hub can be moved again |
| `hub_grace_hours` | `2` | Game hours after setting a hub in which it can be undone |
| `rule_encumbered` | `1` | `0` allows travel while overburdened |
| `rule_exhausted` | `1` | `0` allows travel while exhausted |
| `rule_injured` | `1` | `0` allows travel while injured |
| `rule_carrying` | `1` | `0` allows travel while hauling a travois, carcass or body |
| `rule_ill` | `1` | `0` allows travel while ill |
| `trip_wait_hours` | `24` | Game hours between trips. `0` removes the limit |
| `curated_only` | `1` | With `hubs=0`: `1` limits travel to the places on the list. `0` allows any interior with a bed |
| `picker_journal` | `1` | `1` picks the destination on the Journal page. `0` uses the map, which only shows places you have charcoal-mapped |
| `test_mode` | `0` | `1` is for testing: travel from any interior to every interior visited in the save, free (no item, food or water, and no pack), with hubs and the fit-to-travel rules off. Places with no region on the page are listed under "Other Places". No time passes |
| `key_next` | `91` (`[`) | Step to the next destination on the map picker |
| `key_go` | `93` (`]`) | Confirm a destination |
| `key_pack_go` | `93` (`]`) | Start the trip from the pack |

Keys are `UnityEngine.KeyCode` numbers.

### Files

In `AddonHost/addons/`, per save:

- `fast-travel-<save>.tsv`: the places you have been inside.
- `fast-travel-<save>.hubs.tsv`: your hub in each region, and the game hour it was set.
- `fast-travel-<save>.import.tsv` and `.scenes2.tsv`: what the import found in the save file.
- `fast-travel-<save>.beds.tsv`: the beds and bedrolls the import found in each interior.
- `fast-travel-<save>.icons`: the map icons the addon has added.

### Your saves

The addon changes your save through the game's own saving: trips save like doors, supplies are used up, and a few map icons are added. `launch.sh` copies the whole save folder to `~/TLD-save-backups/<date-time>` before every launch and keeps the newest ten.

To go back to a backup, quit the game and copy the folder's contents over `~/.local/share/Hinterland/TheLongDark`.

### Not yet confirmed in play

- Hubs: the cooldown, and travel between two hubs under the real rules. Setting and undoing a hub have been done in play.
- The once-a-day limit and the illness rule.
- Outdoor places (the `at:` lines in the names file). Arriving at one has never been run.
- The fit-to-travel rules. None has been seen to stop a trip yet.
- The Blackrock row on the page.
- Stacked food in the pack.
- That a fully packed trip leaves hunger and thirst unchanged.
- In the names file, the three Ash Canyon cabins are confirmed in play; Angler's Den has not been visited in the test save. Places you have not been inside are matched by a guessed name.

### Known limits

- The page is found by its English wording, so it only works with the game set to English.
- A place can only be a hub if the page has a row for its region. The addon adds rows for Blackrock and the DLC regions; places in transition zones cannot be hubs.
- A place with no interior of its own can only be a hub if the names file gives it as a point (see the comments in `fast-travel-places.tsv`). None is defined yet, so regions such as Forlorn Muskeg and Hushed River Valley have no hub.

## Development notes

[docs/NOTES.md](docs/NOTES.md) records what was learned about the game while building this: how its screens behave, what did not work, and why the code does what it does.

## Writing an addon

1. Create `addons/<name>/<name>.c` and include `tld_host.h`.
2. Export `int tld_addon_load(const TldHost *host)` and, if needed, `void tld_addon_update(void)`.
   - `tld_addon_update` runs once a frame, before the game's own updates.
   - `void tld_addon_late_update(void)` is optional. It runs after them, which is where to change text the game rewrites every frame.
   - `void tld_addon_unload(void)` is optional. It runs before a reload.
3. Look up classes, methods and fields by name, then call `host->invoke`.

To see what a class offers, start the game with `TLD_DUMP` set. The signatures land in `AddonHost/dumps/`.

```sh
TLD_DUMP="GameManager,PlayerManager" make run
```

You can also list classes, one per line, in `AddonHost/dumps/request.txt`. Write a nested class as `Outer/Inner`. They are dumped on the next launch.

A method's name does not tell you what it does. To see what it calls, start the game once with `TLD_METHOD_MAP=1`. This writes `AddonHost/dumps/method-map.txt`, which gives the address of every game method. Disassemble that address in `GameAssembly.dylib` with `xcrun llvm-objdump` and look up the call targets in the same file.

## Limits

- Tested on game version 2.61 (Unity 6000.0.60f1). A game update can rename the methods an addon uses; the addon then logs what is missing and disables itself.
- Addons are native C, not C#. Existing MelonLoader mods do not load.
- If the game crashed on its last run, macOS shows a "reopen windows" prompt before the game starts. Answer it, or the game sits idle.
