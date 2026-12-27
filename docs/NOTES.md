# Development notes

What was learned about The Long Dark while building the fast travel addon: how parts of the game behave, what did not work, and why the code does what it does. Read this before changing the addon.

Everything here is for the Mac Steam build, game version 2.61. Names of game classes, fields and methods are the game's own.

## Working on the addon

- **Live reload.** `make install` while the game runs replaces the addon within about a second. The game pauses in the background, so the swap happens when you switch back to it.
- **Never install during a trip.** A reload used to drop a trip that was passing time: the hours and supplies were spent and the player stayed put. A trip is now handed to the new copy, but check `host.log` for a trip in progress before installing anyway.
- **Settings and the names file are read at load.** A change to either needs a reload.
- **Finding game code.** `AddonHost/dumps/` holds class dumps, and `dumps/method-map.txt` maps every method to its address in `GameAssembly.dylib`. Thin the library to arm64 with `lipo` before disassembling: addresses in the universal file are offset.

## The Journal page

The picker is the Journal's Cartography page (`Panel_Log`), reworded.

- **The page rebuilds its list with new objects** in `UpdateCartographyPage`. Refilling rows in place does not redraw them. The first region object is kept as a marker: when it changes, the game has rebuilt the page.
- **The scrollbar is sized for the game's own rows.** Rows added afterwards cannot be scrolled to until `numberOfSteps` on the bar is set again (rows minus visible rows, plus one).
- **Blackrock is not in the game's region list.** The addon adds a row for it. The prison's interiors report `BlackrockPrisonSurvivalZone` as their outdoor scene and are counted as Blackrock.
- **Selecting a row** is done with `OnSurveyRegionClicked(index)`, where the index counts from the first visible row. Set `m_SurveyRegionIndexOffset` and the scrollbar value first.

### The Force Reveal button

The page's button is the game's Force Reveal toggle. A click runs `OnForceRevealHiddenDetailsToggle`, which rebuilds the whole page and drops the selection.

- First version: treat the rebuild as the click. It worked, but the list visibly reset to the top.
- Second version: repair the page in the late update of the same frame. Less flicker, not none.
- Current version: while the page is ours, the button's `onClick` list is made to look empty (its `_size` is set to 0 and restored when the Journal closes), so nothing rebuilds. The click is read from the button's own state: `Pressed`, then `Hover`.

The old rebuild detection is still there as a fallback, in case the toggle is reached some other way, such as a controller shortcut.

### Messages over the Journal

HUD messages are drawn under the Journal, so they cannot be seen while it is open. The game's other screens behave the same. A refused action plays `GameAudioManager.PlayGUIError` and leaves its reason on the page's text line.

## The space bar menu

Entries are added to the Navigation ring of `Panel_ActionsRadial` with `AddRadialSelection`.

- **An entry needs a `System.Action`.** The addon cannot make one, so it borrows the game's own "open the Journal" action from `GetDelegateForRadial` and then takes over the Journal when it opens. Which entry was chosen is worked out from which one was hovered last.
- **Icons.** An entry added with another entry's `RadialInfo` (shelter, rock cache) came up blank, even as a copy of the map's with only the sprite name changed. The reason was not found. What works: add the entry with the map's `RadialInfo`, then call `OverrideSpriteWithGearIcon(textureName, …)` on the arm, which is how the menu shows gear. The hub entry uses `ico_GearItem__BedRoll`.
- **The shelter entry is not usable indoors,** so its `RadialInfo` cannot be borrowed for something that is.

## Places

- **An interior is known by its scene save name,** which is unique per building. Many have only a generic display name ("Cabin", "Cave"), which is what the names file is for.
- **Places from the save file may have no arrival point.** The game uses the interior's default entrance. This has worked for every one tried.
- **Places whose door has no map icon cannot be placed in a region from the save.** A small table in the code places the known ones; the rest get their region when the player sees the door or walks in.
- **Do not take the region from the transition data after a fast travel arrival.** It still holds the region travelled from.
- **Some bases have no interior at all.** The Mountaineer's Hut and the Blackrock workshop are part of their outdoor scene, with no loading screen. The names file can give such a place as a point (`at:x,y,z`). Arriving at one is untested.
- **After arriving, forget the place left.** The scene is not followed during a trip, and the bed check once ran against the new scene under the old place's name.

## Travel rules

The player's state is read from the components on `GameManager`: `GetEncumberComponent().IsEncumbered()`, `GetFatigueComponent().IsExhausted()`, and one component per affliction (`HasBloodLoss`, `HasBrokenRib`, `HasSprainedAnkle`, and so on). A carried travois, carcass or body is `BigCarrySystem.Instance.CarriedItem`.

- Broken ribs stay until healed, days after treatment, so that rule blocks the longest.
- Frostbite is permanent and is deliberately not a rule.

## Things that did not work

- **MelonLoader on the Mac build.** Cpp2IL cannot find the code registration in the universal `GameAssembly.dylib`. See the README for the issue link. This is why the host exists.
- **`TimeOfDay.Accelerate` for passing time.** It starts the speed-up and leaves stopping it to the caller. `AccelerateTime` runs for a set duration and restores normal speed itself.
- **Using the map as the picker.** It only shows places the player has charcoal-mapped.
