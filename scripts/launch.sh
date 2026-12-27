#!/bin/bash
# Starts The Long Dark with the addon host loaded.
#
# Steam: set the game's Launch Options to (absolute path, with quotes):
#   "/path/to/TheLongDark/AddonHost/launch.sh" %command%
# Terminal: run it with no arguments.
set -e

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="$DIR/libtldhost.dylib"
APP="$(dirname "$DIR")/tld.app"
BINARY="$APP/Contents/MacOS/tld"

if [ $# -eq 0 ]; then
    # Outside Steam the game needs its app id to start.
    export SteamAppId=305620 SteamGameId=305620
    set -- "$BINARY"
elif [ -d "$1" ] && [ "${1%.app}" != "$1" ]; then
    # Steam may hand us the .app bundle; run the binary inside it instead,
    # because launching the bundle drops DYLD_INSERT_LIBRARIES.
    shift
    set -- "$BINARY" "$@"
fi

# Copy the saves aside before every launch and keep the newest ten copies.
SAVES="$HOME/.local/share/Hinterland/TheLongDark"
BACKUPS="$HOME/TLD-save-backups"
if [ -d "$SAVES" ]; then
    mkdir -p "$BACKUPS"
    cp -Rp "$SAVES" "$BACKUPS/$(date +%Y%m%d-%H%M%S)" 2>/dev/null || true
    ls -1d "$BACKUPS"/20* 2>/dev/null | sort -r | tail -n +11 | while read -r old; do
        case "$old" in "$BACKUPS"/20*) rm -rf "$old" ;; esac
    done
fi

# List the places each save has already visited, for the fast travel addon.
if [ -d "$SAVES/Survival" ] && [ -f "$DIR/import_saves.py" ] && [ -x /usr/bin/python3 ]; then
    mkdir -p "$DIR/addons" "$DIR/logs"
    /usr/bin/python3 -I "$DIR/import_saves.py" "$SAVES/Survival" "$DIR/addons" >> "$DIR/logs/import.log" 2>&1 || true
fi

if [ ! -f "$HOST" ]; then
    echo "tld-addon-host: $HOST missing, starting without addons" >&2
    exec "$@"
fi

INSERT="$HOST${STEAM_DYLD_INSERT_LIBRARIES:+:$STEAM_DYLD_INSERT_LIBRARIES}"

# Steam runs under Rosetta, so force the arm64 slice to match the host.
# arch is SIP-protected and strips DYLD_* from its own environment, so the
# variable is passed with -e.
exec /usr/bin/arch -arm64 -e "DYLD_INSERT_LIBRARIES=$INSERT" "$@"
