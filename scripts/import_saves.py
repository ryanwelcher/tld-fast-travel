#!/usr/bin/python3
"""Lists the interiors each survival save has already visited.

Usage: import_saves.py <saves/Survival folder> <AddonHost/addons folder>

Reads the saves without changing them and writes, per save,
fast-travel-<save>.import.tsv for the fast travel addon to merge.

A save is LZF-compressed JSON. Its m_Dict holds one entry per visited scene.
A building that reuses a shared interior is stored as <Scene>_<door GUID>, and
the outdoor scene's door list holds that GUID with the door's position, which
gives the region and the place on the ground. Interiors with a scene of their
own carry no such link and are left for the addon to find from the doors.
"""
import base64
import json
import os
import re
import sys

last_named = []
GUID = re.compile(r"^(.+)_([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12})$")


def lzf(data):
    out = bytearray()
    i, n = 0, len(data)
    while i < n:
        c = data[i]
        i += 1
        if c < 32:
            out += data[i:i + c + 1]
            i += c + 1
            continue
        length = c >> 5
        ref = len(out) - ((c & 0x1F) << 8) - 1
        if length == 7:
            length += data[i]
            i += 1
        ref -= data[i]
        i += 1
        for _ in range(length + 2):
            out.append(out[ref])
            ref += 1
    return bytes(out)


def scene_entry(value):
    raw = base64.b64decode(value) if isinstance(value, str) else bytes(value)
    return json.loads(lzf(raw))


SPECIAL = ("boot", "global", "info", "screenshot", "sandbox_global")


def named(scenes):
    """Interiors with a scene of their own, and the save's map icons.

    Nothing in the save ties such an interior to a door, but the map data
    holds an icon for each building by its name id. The addon asks the game
    for a scene's name id and finds the icon, which gives region and place.
    """
    rows = []
    try:
        maps = json.loads(scene_entry(scenes["global"])["m_MapDataSerialized"])["m_MapSaveDataDict"]
    except Exception:
        return rows
    for key in scenes:
        if key in SPECIAL or key in maps or GUID.match(key) or key.endswith(("Region", "Zone", "ZoneB")):
            continue
        rows.append("S\t%s" % key)
    for region, text in maps.items():
        for item in json.loads(text):
            icon = json.loads(item)
            pos = icon.get("m_PositionOnMap") or []
            loc = icon.get("m_LocationNameLocID") or ""
            if len(pos) == 2 and loc and icon.get("m_SpriteName") and not icon.get("m_IsDetail"):
                rows.append("I\t%s\t%s\t%f\t%f" % (region, loc, pos[0], pos[1]))
    return rows


def beds(scenes):
    """For each scene, how many beds and loose bedrolls the save has in it.

    A scene's record lists its beds by id, whether they came with the building
    or were placed in safehouse customization; one that was packed away is
    marked removed in the customization data. A bedroll left on the floor is
    an item in the scene's gear list.
    """
    rows = []
    for key, value in scenes.items():
        if key in SPECIAL:
            continue
        try:
            entry = scene_entry(value)
            if not isinstance(entry, dict) or "m_BedSerialized" not in entry:
                continue
            text = json.dumps(entry).replace("\\", "")
            listed = json.loads(entry.get("m_BedSerialized") or "{}").get("strings", [])
            count = 0
            for item in listed:
                guid = json.loads(item).get("m_Guid") or ""
                removed = guid and re.search(r'"m_Guid":\s*"%s",\s*"m_State":\s*"Removed"' % re.escape(guid), text)
                count += 0 if removed else 1
            rolls = str(entry.get("m_GearManagerSerialized") or "").count("GEAR_BedRoll")
        except Exception:
            continue
        rows.append("%s\t%d\t%d" % (key, count, rolls))
    return rows


def places(path):
    scenes = json.loads(lzf(open(path, "rb").read())).get("m_Dict", {})
    global last_named, last_beds
    last_named = named(scenes)
    last_beds = beds(scenes)
    wanted = {}
    for key in scenes:
        m = GUID.match(key)
        if m:
            wanted[m.group(2)] = (key, m.group(1))
    rows = []
    for region, value in scenes.items():
        if not wanted or GUID.match(region) or region in ("boot", "global", "info", "screenshot", "sandbox_global"):
            continue
        try:
            doors = json.loads(scene_entry(value).get("m_LoadSceneTriggersSerialized") or "{}").get("strings", [])
        except Exception:
            continue
        for text in doors:
            try:
                door = json.loads(text)
            except Exception:
                continue
            hit = wanted.get(door.get("m_GUID"))
            pos = door.get("m_Position")
            if not hit or not door.get("m_Explored") or not pos or len(pos) != 3:
                continue
            rows.append("%s\t%s\t-\t-\t-\t-\t%s\t%f\t%f\t%f\t-\t0" % (hit[0], hit[1], region, pos[0], pos[1], pos[2]))
    return rows


def main():
    saves, out_dir = sys.argv[1], sys.argv[2]
    for name in sorted(os.listdir(saves)):
        if not re.match(r"^sandbox\d+$", name):
            continue
        src = os.path.join(saves, name)
        dst = os.path.join(out_dir, "fast-travel-%s.import.tsv" % name)
        dst_named = os.path.join(out_dir, "fast-travel-%s.scenes2.tsv" % name)
        dst_beds = os.path.join(out_dir, "fast-travel-%s.beds.tsv" % name)
        if all(os.path.exists(f) and os.path.getmtime(f) >= os.path.getmtime(src) for f in (dst, dst_named, dst_beds)):
            continue
        try:
            rows = places(src)
        except Exception as error:
            print("import_saves: %s skipped: %s" % (name, error))
            continue
        with open(dst + ".tmp", "w") as f:
            f.write("".join(row + "\n" for row in rows))
        os.replace(dst + ".tmp", dst)
        with open(dst_named + ".tmp", "w") as f:
            f.write("".join(row + "\n" for row in last_named))
        os.replace(dst_named + ".tmp", dst_named)
        with open(dst_beds + ".tmp", "w") as f:
            f.write("".join(row + "\n" for row in last_beds))
        os.replace(dst_beds + ".tmp", dst_beds)
        print("import_saves: %s: %d place(s), %d named scene(s)" % (name, len(rows), sum(r.startswith("S") for r in last_named)))


if __name__ == "__main__":
    main()
