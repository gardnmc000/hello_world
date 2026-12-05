#!/usr/bin/env bash
#
# Publishes a signed firmware image for over-the-air update, and chooses which units
# are offered it. Run from Git Bash in the repository. See docs/ota-phase2-design.md, 6a.
#
#   server/deploy/release.sh status
#       What is on offer now, to whom, and each unit's last report.
#
#   server/deploy/release.sh publish <image.bin> <unit-id>... [-y]
#   server/deploy/release.sh publish <image.bin> --all [-y]
#       Checks the image (ESP32 app, version, size, signed with our key), shows what
#       will change, asks to confirm (-y skips that), then puts the image and the
#       rollout list in place together. --all offers it to every unit.
#
#   server/deploy/release.sh units <unit-id>... [-y]
#   server/deploy/release.sh units --all [-y]
#       Changes who is offered the current image, without changing the image.
#
#   server/deploy/release.sh report <unit-id> [count]
#       Prints the unit's latest status report (firmware 1.5.2 on: network, serving cell,
#       battery, settings...), or with a count, lists its latest reports. Reports are in
#       ~/clips/<unit-id>/reports on the server, one per connection.
#
#   server/deploy/release.sh withdraw [-y]
#       Removes the image; every unit is then told there is nothing new.
#
#   server/deploy/release.sh config [-y]
#       Unit settings live in server/config.cfg: edit it, then run this.
#       It checks every setting against the names and ranges in main/bw_settings.c,
#       lists every value beside the one on the server now and, if anything differs,
#       asks to publish. Units on 1.5.0+ fetch it at their next connection. A setting
#       left commented out takes the firmware default.
#       One unit can have its own: server/config-<id>.cfg lists only the settings that
#       differ for it (e.g. a bench unit's upload hours). It is published as config.cfg
#       with those values in place, and the server sends it to that unit instead.
#       Delete the file and run this again to put the unit back on config.cfg.
#
# Unit ids are the 6 MAC hex digits in a unit's clip names, e.g. f30f1c.

set -euo pipefail

HOST=mike@10.147.20.210
FW_DIR=firmware                                   # relative to the server account's home
KEY=C:/Users/gardn/keys/bird_watch_signing.pem
PYTHON=C:/Espressif/python_env/idf5.3_py3.11_env/Scripts/python.exe
MAX_IMAGE=$((3 * 1024 * 1024))                    # one app partition
MAX_CONFIG=1024                                   # BW_SETTINGS_MAX_TEXT in main/bw_settings.h
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SETTINGS_C="$REPO/main/bw_settings.c"
CONFIG_FILE="$REPO/server/config.cfg"             # the one settings file

die()  { echo "release: $*" >&2; exit 1; }
note() { echo "== $*"; }

# ssh that leaves standard input alone, so it cannot swallow the answer to a prompt
remote() { ssh -n "$HOST" "$@"; }

confirm() {
    [[ "$ASSUME_YES" == 1 ]] && return 0
    local answer=""
    read -r -p "$1 [y/N] " answer || true
    [[ "$answer" == y || "$answer" == Y ]] || die "cancelled; nothing changed"
}

# Prints the version from an image's app description (offset 32, magic 0xABCD5432)
image_version() {
    "$PYTHON" -I -c '
import struct, sys
data = open(sys.argv[1], "rb").read(32 + 48 + 32)
if len(data) < 80 or struct.unpack_from("<I", data, 32)[0] != 0xABCD5432:
    sys.exit("not an ESP32 app image")
print(data[48:80].split(b"\0")[0].decode())
' "$1"
}

check_ids() {
    for id in "$@"; do
        [[ "$id" =~ ^[0-9a-f]{1,8}$ ]] || die "'$id' is not a unit id (lowercase hex, e.g. f30f1c)"
    done
}

# Builds the new devices.txt contents for the given ids, or "--all"
devices_text() {
    if [[ "$1" == --all ]]; then
        echo ""
    else
        echo "# Units offered ~/firmware/bird_watch.bin, one device id per line."
        echo "# Written by server/deploy/release.sh on $(date -u '+%Y-%m-%d %H:%M UTC')."
        printf '%s\n' "$@"
    fi
}

show_status() {
    ssh "$HOST" bash -s <<'EOF'
cd ~/firmware 2>/dev/null || { echo "No ~/firmware folder on the server"; exit 0; }
if [ -f bird_watch.bin ]; then
    ver=$(dd if=bird_watch.bin bs=1 skip=48 count=32 2>/dev/null | tr -d '\0')
    echo "On offer:   $ver  ($(stat -c %s bird_watch.bin) bytes, $(stat -c %y bird_watch.bin | cut -c1-16))"
    echo "SHA-256:    $(sha256sum bird_watch.bin | cut -c1-64)"
else
    echo "On offer:   nothing (no bird_watch.bin)"
fi
if [ -f devices.txt ]; then
    echo "Offered to: $(grep -v '^[[:space:]]*#' devices.txt | sed 's/#.*//' | tr -s ' \n' ' ')"
else
    echo "Offered to: every unit (no devices.txt)"
fi
[ -f test_cutoff ] && echo "WARNING:    test_cutoff is present ($(cat test_cutoff) bytes); no download can complete"
if [ -f config.cfg ]; then
    echo "Settings:   config.cfg, CRC $(gzip -c config.cfg | tail -c8 | od -An -tx4 -N4 | tr -d ' '), $(stat -c %s config.cfg) bytes, $(stat -c %y config.cfg | cut -c1-16)"
else
    echo "Settings:   no config.cfg (units keep the settings they last received)"
fi
for u in config-*.cfg; do
    [ -f "$u" ] && echo "            $u for unit $(basename "$u" .cfg | cut -c8-), CRC $(gzip -c "$u" | tail -c8 | od -An -tx4 -N4 | tr -d ' ')"
done
echo
echo "Unit reports (latest HELLO from each):"
for f in status/*; do
    [ -f "$f" ] || continue
    awk -F= -v id="$(basename "$f")" '
        { v[$1] = $2 }
        END { printf "  %-8s %-8s %s  battery %s mV  trial %s  last reset %s%s\n",
                     id, v["version"], v["time"], v["battery_mv"], v["on_trial"],
                     (v["last_reset"] == "" ? "?" : v["last_reset"]),
                     (v["rolled_back"] == "" ? "" : "  rolled back " v["rolled_back"])
              if ("config_current" in v)
                  printf "           settings %s%s, current: %s%s\n", v["config"],
                         (v["config_file"] == "" || v["config_file"] == "config.cfg" ? "" : " (own file " v["config_file"] ")"),
                         v["config_current"],
                         (v["config_refused"] + 0 > 0 ? ", " v["config_refused"] " value(s) REFUSED" : "")
              if ("network" in v)
                  printf "           network %s (%s), %s, signal %s\n",
                         (v["network"] == "" ? "?" : v["network"]), (v["network_code"] == "" ? "?" : v["network_code"]),
                         (v["radio"] == "" ? "?" : v["radio"]), v["signal"] }' "$f"
    latest=$(ls -t ~/clips/"$(basename "$f")"/reports/S*.txt 2>/dev/null | head -1)
    [ -n "$latest" ] && echo "           latest report $(basename "$latest") ($(stat -c %y "$latest" | cut -c1-16)); see: release.sh report $(basename "$f")"
    # 1.8.1 on: the backlog the unit had when it made that report
    [ -n "$latest" ] && awk -F= '
        { v[$1] = $2 }
        END { if ("pending_clips" in v)
                  printf "           waiting on the card then: %s clips, %s KB%s\n", v["pending_clips"], v["pending_kb"],
                         (v["pending_clips"] + 0 > 0 ? ", oldest " v["pending_oldest"] : "") }' "$latest"
done
EOF
}

# Writes devices.txt (or removes it, for --all) on the server, via a temporary file
install_devices() {
    local text
    text=$(devices_text "$@")
    if [[ "$1" == --all ]]; then
        remote "rm -f ~/$FW_DIR/devices.txt"
    else
        printf '%s\n' "$text" | ssh "$HOST" "cat > ~/$FW_DIR/devices.new && mv ~/$FW_DIR/devices.new ~/$FW_DIR/devices.txt"
    fi
}

# check_settings <clean-out> <live> <have_live 0|1> <settings file>...
# Checks every setting in the files against the firmware's own table of names and
# ranges (a later file's value replaces an earlier one's: a unit's overrides), writes
# just the settings (no comments) to <clean-out>, which is what units receive, and
# lists every value beside the one on the server now. Fails if any value is wrong.
check_settings() {
    "$PYTHON" -I - "$SETTINGS_C" "$@" <<'PY'
import re, sys, math, glob, os
src_path, out_path, live_path, have_live, *cfg_paths = sys.argv[1:]
have_live = have_live == "1"
# Numeric #defines from the firmware headers, so each setting's default expression
# (e.g. BW_RECORD_INTERVAL / 1000) can be worked out the way the compiler does
macros = {}
for h in glob.glob(os.path.join(os.path.dirname(src_path), "*.h")):
    for m in re.finditer(r'^\s*#define\s+(\w+)\s+([^\n]*?)\s*(?:/[/*].*)?$', open(h).read(), re.M):
        macros[m.group(1)] = re.sub(r'(\d+(?:\.\d*)?)[fFuUlL]+\b', r'\1', m.group(2))
def expand(expr, depth=0):
    if depth > 5:
        return "?"
    return re.sub(r'\b[A-Z_][A-Z0-9_]*\b', lambda m: "(" + expand(macros.get(m.group(0), "?"), depth + 1) + ")", expr)
def evaluate(expr):
    e = expand(expr)
    if not re.fullmatch(r'[\d.\s()+\-*/]+', e):
        return None
    try:
        return float(eval(e, {"__builtins__": {}}))
    except Exception:
        return None
table = {}
for m in re.finditer(r'\{"(\w+)",\s*SET_(FLOAT|U32),\s*F\(\w+\),\s*([^,]+),\s*([-\d.]+),\s*([-\d.]+)\}', open(src_path).read()):
    table[m.group(1)] = (m.group(2), float(m.group(4)), float(m.group(5)), evaluate(m.group(3).strip()))
if not table:
    sys.exit("could not read the settings table from " + src_path)

def parse(path, problems, values):
    for n, raw in enumerate(open(path, encoding="ascii", errors="replace"), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        where = f"{os.path.basename(path)} line {n}"
        if "=" not in line:
            problems.append(f"{where}: no '=' in '{line}'"); continue
        key, val = (p.strip() for p in line.split("=", 1))
        if key not in table:
            problems.append(f"{where}: unknown setting '{key}' (known: {', '.join(table)})"); continue
        kind, lo, hi, _ = table[key]
        try:
            v = float(val)
        except ValueError:
            problems.append(f"{where}: {key}={val} is not a number"); continue
        if not math.isfinite(v) or v < lo or v > hi or (kind == "U32" and v != int(v)):
            problems.append(f"{where}: {key}={val} is outside {lo:g} to {hi:g}" + (" (whole numbers)" if kind == "U32" else "")); continue
        values.pop(key, None)       # an override takes the place of the earlier value
        values[key] = (val, v)

def windows(values, problems):
    for a, b in (("active_start_hour", "active_end_hour"), ("upload_start_hour", "upload_end_hour")):
        s, e = values.get(a, ("", 0))[1], values.get(b, ("", 24))[1]
        if s == e:
            problems.append(f"{a} and {b} are both {s:g}: that window is empty")
    if "modem_baud" in values and values["modem_baud"][1] not in (115200, 230400, 460800, 921600):
        problems.append(f"modem_baud={values['modem_baud'][0]} is not one of 115200, 230400, 460800, 921600")

problems, values = [], {}
for p in cfg_paths:
    parse(p, problems, values)
windows(values, problems)
for p in problems:
    print("    " + p)
if problems:
    sys.exit(1)
# A file with no settings must still reach the units (an empty file means "no
# settings on the server", and units would keep their old ones), so it becomes a
# comment, which units apply as "everything at its default"
text = "".join(f"{k}={val}\n" for k, (val, _) in values.items()) or "# all firmware defaults\n"
open(out_path, "w", newline="\n").write(text)
live = {}
if have_live:
    parse(live_path, [], live)

def shown(vals, k):
    d = table[k][3]
    return (f"{vals[k][1]:g}", "set") if k in vals else ("?" if d is None else f"{d:g}", "default")
print(f"    {'setting':<22} {'this file':<19} {'server now' if have_live else 'server now: no settings file'}")
for k in table:
    v, how = shown(values, k)
    lv, lhow = shown(live, k)
    differs = have_live and v != lv
    right = f"{lv:<9} {lhow:<9}" if have_live else ""
    print(f"    {k:<22} {v:<9} {how:<9} {right}" + ("<- changes" if differs else ""))
PY
}

# ---------------------------------------------------------------------------------

ASSUME_YES=0
ARGS=()
for a in "$@"; do
    if [[ "$a" == -y ]]; then ASSUME_YES=1; else ARGS+=("$a"); fi
done
set -- "${ARGS[@]+"${ARGS[@]}"}"

command=${1:-status}
shift || true

case "$command" in
status)
    show_status
    ;;

publish)
    [[ $# -ge 2 ]] || die "usage: release.sh publish <image.bin> <unit-id>... | --all [-y]"
    image=$1; shift
    [[ -f "$image" ]] || die "no such file: $image"
    [[ "$1" == --all && $# -eq 1 ]] || check_ids "$@"

    size=$(stat -c %s "$image")
    (( size > 0 && size <= MAX_IMAGE )) || die "$image is $size bytes; an app partition holds $MAX_IMAGE"
    version=$(image_version "$image") || die "$image is not an ESP32 app image"

    note "Checking the signature against $KEY"
    "$PYTHON" -m espsecure verify_signature --version 2 --keyfile "$KEY" "$image" > /dev/null 2>&1 \
        || die "$image is not signed with our key; units would refuse it"

    sha=$(sha256sum "$image" | cut -c1-64)
    current=$(remote "cd ~/$FW_DIR 2>/dev/null && [ -f bird_watch.bin ] && dd if=bird_watch.bin bs=1 skip=48 count=32 2>/dev/null | tr -d '\0'" || true)
    current_sha=$(remote "cd ~/$FW_DIR 2>/dev/null && [ -f bird_watch.bin ] && sha256sum bird_watch.bin | cut -c1-64" || true)
    if [[ -n "$current" && "$current" == "$version" && "$current_sha" != "$sha" ]]; then
        die "version $version is already on offer with different contents; give this build a new version number"
    fi

    echo
    echo "Image:      $image"
    echo "Version:    $version  ($size bytes, signed, SHA-256 ${sha:0:16}...)"
    echo "Replaces:   ${current:-nothing}"
    if [[ "$1" == --all ]]; then echo "Offer to:   every unit"; else echo "Offer to:   $*"; fi
    echo
    confirm "Publish $version?"

    note "Uploading"
    remote "mkdir -p ~/$FW_DIR/status"
    scp -q "$image" "$HOST:$FW_DIR/bird_watch.new"
    remote_sha=$(remote "sha256sum ~/$FW_DIR/bird_watch.new | cut -c1-64")
    [[ "$remote_sha" == "$sha" ]] || { remote "rm -f ~/$FW_DIR/bird_watch.new"; die "upload damaged (SHA-256 mismatch); nothing changed"; }

    # Rollout list first, then the image, so the new list never applies to the old image
    # for longer than the moment between the two renames
    install_devices "$@"
    remote "mv ~/$FW_DIR/bird_watch.new ~/$FW_DIR/bird_watch.bin"
    note "Published"
    show_status
    ;;

units)
    [[ $# -ge 1 ]] || die "usage: release.sh units <unit-id>... | --all [-y]"
    [[ "$1" == --all && $# -eq 1 ]] || check_ids "$@"
    if [[ "$1" == --all ]]; then echo "Offer the current image to every unit."; else echo "Offer the current image to: $*"; fi
    confirm "Change the rollout list?"
    install_devices "$@"
    show_status
    ;;

report)
    [[ $# -ge 1 && $# -le 2 ]] || die "usage: release.sh report <unit-id> [count]"
    check_ids "$1"
    if [[ $# -eq 2 ]]; then
        [[ "$2" =~ ^[0-9]+$ ]] || die "count must be a number"
        remote "ls -lt --time-style=+'%Y-%m-%d %H:%M' ~/clips/$1/reports/S*.txt 2>/dev/null | head -$2 | awk '{print \$6, \$7, \$8}'" \
            || die "no reports from $1"
    else
        remote "f=\$(ls -t ~/clips/$1/reports/S*.txt 2>/dev/null | head -1); [ -n \"\$f\" ] || exit 1; echo \"== \$(basename \$f)\"; cat \"\$f\"" \
            || die "no reports from $1 (units send them from firmware 1.5.2)"
    fi
    ;;

withdraw)
    confirm "Withdraw the image on offer? Every unit will be told there is nothing new."
    remote "rm -f ~/$FW_DIR/bird_watch.bin ~/$FW_DIR/bird_watch.new"
    note "Withdrawn"
    show_status
    ;;

config)
    [[ $# -eq 0 ]] || die "usage: release.sh config [-y]   (the settings are in server/config.cfg and server/config-<id>.cfg)"
    [[ -f "$CONFIG_FILE" ]] || die "no $CONFIG_FILE in the repository"
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT

    # What the server should hold: config.cfg for every unit, and config-<id>.cfg for
    # each unit with its own file in the repository (config.cfg plus its overrides)
    targets=(config.cfg)
    for f in "$REPO"/server/config-*.cfg; do
        [[ -e "$f" ]] || continue
        id=$(basename "$f" .cfg); id=${id#config-}
        check_ids "$id"
        targets+=("config-$id.cfg")
    done
    on_server=$(remote "cd ~/$FW_DIR 2>/dev/null && ls config-*.cfg 2>/dev/null" || true)

    changed=()
    for t in "${targets[@]}"; do
        if [[ "$t" == config.cfg ]]; then
            sources=("$CONFIG_FILE"); who="every unit without its own file"
        else
            sources=("$CONFIG_FILE" "$REPO/server/$t"); who="unit ${t#config-}"; who=${who%.cfg}
        fi
        have_live=1
        remote "cat ~/$FW_DIR/$t 2>/dev/null" > "$work/$t.live" || have_live=0
        note "$t, for $who: checking ${sources[*]##*/} against $(basename "$SETTINGS_C")"
        check_settings "$work/$t.clean" "$work/$t.live" "$have_live" "${sources[@]}" || die "fix the settings above; nothing changed"
        size=$(stat -c %s "$work/$t.clean")
        (( size <= MAX_CONFIG )) || die "$t comes to $size bytes; units accept at most $MAX_CONFIG"
        if [[ $have_live == 1 ]] && cmp -s "$work/$t.clean" "$work/$t.live"; then
            echo "    The server already has these settings."
        else
            changed+=("$t")
            crc=$("$PYTHON" -I -c 'import sys, zlib; print("%08x" % zlib.crc32(open(sys.argv[1], "rb").read()))' "$work/$t.clean")
            echo "    To publish: $size bytes as sent, CRC $crc"
        fi
        echo
    done

    # A unit file on the server whose repository file has gone: that unit goes back to config.cfg
    removed=()
    for r in $on_server; do
        [[ " ${targets[*]} " == *" $r "* ]] || removed+=("$r")
    done
    for r in "${removed[@]}"; do
        echo "To remove:  $r (no server/$r in the repository; unit ${r#config-} goes back to config.cfg)"
    done

    if (( ${#changed[@]} == 0 && ${#removed[@]} == 0 )); then
        echo "The server already has all these settings; nothing to publish."
        exit 0
    fi
    echo "Applies to: units on firmware 1.5.0 or later, at their next connection"
    echo
    confirm "Publish these settings?"
    remote "mkdir -p ~/$FW_DIR"
    for t in "${changed[@]}"; do
        scp -q "$work/$t.clean" "$HOST:$FW_DIR/$t.new"
        remote "mv ~/$FW_DIR/$t.new ~/$FW_DIR/$t"
    done
    for r in "${removed[@]}"; do
        remote "rm -f ~/$FW_DIR/$r"
    done
    note "Published"
    show_status
    ;;

*)
    die "unknown command '$command' (status, publish, units, report, withdraw, config)"
    ;;
esac
