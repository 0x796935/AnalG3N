#!/system/bin/sh
# odji_agent.sh — on-device reconcile + start/stop + opt-in boot hook.
#
# This is the device half of the odji-mods control plane. The host CLI
# (mods/host/odji_ctl.py) owns intent; this script only materializes that
# intent on the device and starts the UI with the right LD_PRELOAD, or puts
# the stock UI back.
#
# Hard limits (AGENTS.md):
#   * Never writes partitions, /system or boot images. No flashing.
#   * Writes only /data/local/tmp/odji and (with install-persist) one
#     delimited block appended to /data/dji/boot-adb.sh.
#   * The kill switch is /data/local/tmp/odji/DISABLED: present => stock UI,
#     no mods, even at boot.
#   * install-persist is opt-in and reversible: uninstall-persist removes
#     exactly the block it added and leaves a backup named
#     /data/dji/boot-adb.sh.odji-manager-bak.
#
# Usage:
#   sh odji_agent.sh status
#   sh odji_agent.sh reconcile
#   sh odji_agent.sh start
#   sh odji_agent.sh stop
#   sh odji_agent.sh boot
#   sh odji_agent.sh install-persist [--dry-run]
#   sh odji_agent.sh uninstall-persist [--dry-run]
#
# Env (all optional; defaults match mods/manifest.toml):
#   ODJI_STATE_DIR  state dir          (/data/local/tmp/odji)
#   ODJI_MODS_DIR   flat module dir    (/vendor)
#   ODJI_LOADER     loader path        (/vendor/libodji_loader.so)
#   ODJI_UI_BIN     UI binary          (/system/bin/dji_glasses)
#   ODJI_UI_ARGS    UI arguments       (-g -f)
#   ODJI_BOOT_SH    boot primitive     (/data/dji/boot-adb.sh)
#
# MIT, original code. Own hardware only.
set -u

STATE=${ODJI_STATE_DIR:-/data/local/tmp/odji}
MODS=${ODJI_MODS_DIR:-/vendor}
LOADER=${ODJI_LOADER:-/vendor/libodji_loader.so}
UI_BIN=${ODJI_UI_BIN:-/system/bin/dji_glasses}
UI_ARGS=${ODJI_UI_ARGS:--g -f}
BOOT_SH=${ODJI_BOOT_SH:-/data/dji/boot-adb.sh}

LOG=$STATE/agent.log
INTENT=$STATE/mods.enabled
INDEX=$STATE/mods.index
PRELOAD=$STATE/preload.list
DISABLED=$STATE/DISABLED
PERSIST_OFF=$STATE/persist-off
BOOT_ID_FILE=$STATE/agent.boot-id
BLOCK_BEGIN='# >>> odji-mods persist BEGIN'
BLOCK_END='# <<< odji-mods persist END'

log() {
    mkdir -p "$STATE" 2>/dev/null
    printf '%s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || echo now)" "$*" >> "$LOG"
}

die() {
    log "ERROR: $*"
    echo "odji_agent: $*" >&2
    exit 1
}

current_boot() {
    cat /proc/sys/kernel/random/boot_id 2>/dev/null || date +%s
}

selinux_context() {
    cat /proc/self/attr/current 2>/dev/null || echo unknown
}

# Write a file only when the content differs (idempotent, no log spam).
write_if_changed() {
    path=$1
    content=$2
    tmp="$path.tmp.$$"
    printf '%s' "$content" > "$tmp" || return 1
    if [ -f "$path" ] && cmp -s "$tmp" "$path"; then
        rm -f "$tmp"
        return 0
    fi
    mv -f "$tmp" "$path"
}

want_ids() {
    [ -f "$INTENT" ] || return 0
    # one id per line; tolerate CRLF and comments
    tr -d '\r' < "$INTENT" | while IFS= read -r id; do
        case $id in
            ''|'#'*) continue ;;
        esac
        case $id in
            *[!A-Za-z0-9._-]*) log "skip invalid id: $id" >&2; continue ;;
        esac
        echo "$id"
    done
}

# index fields: id <TAB> so <TAB> preload(0|1) <TAB> target(ui|dji_sys) <TAB> type
index_field() {
    id=$1
    field=$2
    [ -f "$INDEX" ] || return 0
    awk -F '\t' -v id="$id" -v f="$field" '
        $0 !~ /^#/ && $1 == id { print $f; exit }' "$INDEX"
}

so_for()    { index_field "$1" 2; }
preload_for() { index_field "$1" 3; }
target_for()  { index_field "$1" 4; }

managed_sos() {
    [ -f "$INDEX" ] || return 0
    awk -F '\t' '$0 !~ /^#/ && NF >= 2 { print $2 }' "$INDEX"
}

build_preload() {
    pl=$LOADER
    for id in $(want_ids); do
        [ "$(preload_for "$id")" = "1" ] || continue
        [ "$(target_for "$id")" = "ui" ] || continue
        so=$(so_for "$id")
        [ -n "$so" ] && pl="$pl:$MODS/$so"
    done
    printf '%s\n' "$pl"
}

build_dji_sys_list() {
    for id in $(want_ids); do
        [ "$(target_for "$id")" = "dji_sys" ] || continue
        so=$(so_for "$id")
        [ -n "$so" ] && echo "$so"
    done
}

# Returns 0 = reconciled, 2 = kill switch / no mods (stock).
reconcile() {
    mkdir -p "$STATE/enabled" 2>/dev/null || die "cannot create $STATE/enabled"

    if [ -f "$DISABLED" ]; then
        for so in $(managed_sos); do rm -f "$STATE/enabled/$so"; done
        write_if_changed "$PRELOAD" "$(printf '%s\n' "$LOADER")"
        rm -f "$STATE/preload.dji_sys.list"
        log "reconcile: DISABLED present -> stock (markers cleared)"
        return 2
    fi

    ids=$(want_ids)
    if [ -z "$ids" ]; then
        for so in $(managed_sos); do rm -f "$STATE/enabled/$so"; done
        write_if_changed "$PRELOAD" "$(printf '%s\n' "$LOADER")"
        rm -f "$STATE/preload.dji_sys.list"
        log "reconcile: no intent -> stock (markers cleared)"
        return 2
    fi

    # Drop every managed marker, then add the intended ones. Markers for
    # legacy/unmanaged .so files are left untouched.
    for so in $(managed_sos); do rm -f "$STATE/enabled/$so"; done
    enabled=0
    for id in $ids; do
        so=$(so_for "$id")
        if [ -z "$so" ]; then
            log "reconcile: $id not in $INDEX (ignored)"
            continue
        fi
        if [ ! -f "$MODS/$so" ]; then
            log "reconcile: $id wanted but $MODS/$so missing (marker not set)"
            continue
        fi
        touch "$STATE/enabled/$so" || die "cannot touch $STATE/enabled/$so"
        enabled=$((enabled + 1))
    done

    write_if_changed "$PRELOAD" "$(build_preload)" || die "cannot write $PRELOAD"
    dji=$(build_dji_sys_list)
    if [ -n "$dji" ]; then
        write_if_changed "$STATE/preload.dji_sys.list" "$(printf '%s\n' "$dji")" \
            || die "cannot write preload.dji_sys.list"
    else
        rm -f "$STATE/preload.dji_sys.list"
    fi
    log "reconcile: $enabled mod(s) marked; preload=$(cat "$PRELOAD" 2>/dev/null)"
    return 0
}

ensure_stock() {
    # Kill any modded launch first, then let init start the stock UI. The
    # loader's kill switch (if present) keeps every mod out of the stock UI.
    killall -9 dji_glasses 2>/dev/null || true
    setprop dji.glasses_service 1 2>/dev/null || true
    sleep 2
    log "stock: dji.glasses_service=1 pid=$(pidof dji_glasses 2>/dev/null || echo none)"
}

rollback() {
    reason=$1
    killall -9 dji_glasses 2>/dev/null || true
    touch "$DISABLED"
    setprop dji.glasses_service 1 2>/dev/null || true
    log "ROLLBACK ($reason): DISABLED written, stock UI requested. " \
        "Inverse: rm -f $DISABLED then odji_ctl.py start --apply --clear-kill-switch"
    sleep 2
}

start_ui() {
    reconcile
    rc=$?
    if [ "$rc" = "2" ]; then
        ensure_stock
        return 0
    fi
    [ "$rc" = "0" ] || { rollback "reconcile failed"; return 1; }

    preload=$(cat "$PRELOAD" 2>/dev/null)
    [ -n "$preload" ] || { rollback "empty preload list"; return 1; }

    # Preflight every preload entry (except the loader, checked separately).
    old_ifs=$IFS
    IFS=:
    for entry in $preload; do
        [ "$entry" = "$LOADER" ] && continue
        [ -f "$entry" ] || { IFS=$old_ifs; rollback "missing preload $entry"; return 1; }
    done
    IFS=$old_ifs
    [ -f "$LOADER" ] || { rollback "missing loader $LOADER"; return 1; }
    [ -x "$UI_BIN" ] || { rollback "missing UI binary $UI_BIN"; return 1; }

    dom=$(selinux_context)
    log "start: domain=$dom preload=$preload"
    case $dom in
        u:r:su:s0)
            log "WARN: starting from su:s0; the UI may lose DCS/network. " \
                "Domain-preserving start must come from dji_services " \
                "(boot hook / blackbox RCE)." ;;
    esac

    before=0
    [ -f "$STATE/loader.log" ] && before=$(wc -c < "$STATE/loader.log" 2>/dev/null || echo 0)

    setprop dji.glasses_service 0 2>/dev/null || true
    killall -9 dji_glasses 2>/dev/null || true
    sleep 1

    setsid /system/bin/sh -c "exec env ODJI_STATE_DIR=$STATE ODJI_MODS_DIR=$MODS LD_PRELOAD=$preload $UI_BIN $UI_ARGS" \
        > "$STATE/agent-ui.out" 2>&1 </dev/null &
    sleep 8

    pid=$(pidof dji_glasses 2>/dev/null || true)
    after=$before
    [ -f "$STATE/loader.log" ] && after=$(wc -c < "$STATE/loader.log" 2>/dev/null || echo "$before")
    if [ -n "$pid" ] && [ "$after" -gt "$before" ]; then
        log "start: OK pid=$pid loader.log grew $before->$after domain=$dom"
        return 0
    fi
    rollback "no UI pid ($pid) or loader.log did not grow ($before->$after); see $STATE/agent-ui.out"
    return 1
}

stop_ui() {
    touch "$DISABLED"
    killall -9 dji_glasses 2>/dev/null || true
    setprop dji.glasses_service 1 2>/dev/null || true
    log "stop: DISABLED written, stock UI requested (inverse: start --clear-kill-switch)"
}

status() {
    echo "state_dir=$STATE"
    echo "mods_dir=$MODS"
    echo "loader=$LOADER"
    echo "ui_bin=$UI_BIN"
    echo "boot_id=$(current_boot)"
    echo "selinux=$(selinux_context)"
    echo "kill_switch=$([ -f "$DISABLED" ] && echo set || echo clear)"
    echo "persist_off=$([ -f "$PERSIST_OFF" ] && echo set || echo clear)"
    echo "intent=$(tr '\n' ' ' < "$INTENT" 2>/dev/null)"
    echo "enabled=$(ls "$STATE/enabled" 2>/dev/null | tr '\n' ' ')"
    echo "preload=$(cat "$PRELOAD" 2>/dev/null)"
    echo "ui_pid=$(pidof dji_glasses 2>/dev/null || echo none)"
    if [ -f "$BOOT_SH" ]; then
        if grep -q "$BLOCK_BEGIN" "$BOOT_SH" 2>/dev/null; then
            echo "persist=installed ($BOOT_SH)"
        else
            echo "persist=absent ($BOOT_SH exists)"
        fi
    else
        echo "persist=absent ($BOOT_SH missing)"
    fi
    echo "frames=$(cat "$STATE/frames" 2>/dev/null)"
}

install_persist() {
    dry=${1:-}
    [ "$STATE" = "/data/local/tmp/odji" ] && [ "$MODS" = "/vendor" ] \
        && [ "$LOADER" = "/vendor/libodji_loader.so" ] \
        || die "install-persist supports the manifest defaults only " \
               "(STATE=/data/local/tmp/odji, MODS=/vendor, LOADER=/vendor/libodji_loader.so)"

    if [ ! -f "$BOOT_SH" ]; then
        die "$BOOT_SH not found; install-persist only extends an existing " \
            "boot primitive (it never creates one)."
    fi
    if grep -q "$BLOCK_BEGIN" "$BOOT_SH" 2>/dev/null; then
        log "install-persist: already present in $BOOT_SH"
        echo "already installed: $BOOT_SH"
        return 0
    fi

    echo "will append this block to $BOOT_SH:"
    printf '%s\n' \
        "$BLOCK_BEGIN (managed by odji_ctl.py install-persist)" \
        "# One self-healing start per boot; respects $DISABLED and $PERSIST_OFF." \
        "# Remove with: odji_ctl.py uninstall-persist --apply" \
        "if [ -f /data/local/tmp/odji/odji_agent.sh ] && [ ! -f /data/local/tmp/odji/persist-off ]; then" \
        "  ODJI_STATE_DIR=/data/local/tmp/odji ODJI_MODS_DIR=/vendor ODJI_LOADER=/vendor/libodji_loader.so \\" \
        "    sh /data/local/tmp/odji/odji_agent.sh boot >> /data/local/tmp/odji/agent.log 2>&1" \
        "fi" \
        "$BLOCK_END"

    if [ "$dry" = "--dry-run" ]; then
        echo "DRY RUN: no write."
        return 0
    fi

    backup="$BOOT_SH.odji-manager-bak"
    [ -f "$backup" ] || cp -p "$BOOT_SH" "$backup" || die "cannot write backup $backup"
    tmp="$STATE/boot-adb.sh.new.$$"
    cp -p "$BOOT_SH" "$tmp" || die "cannot stage $tmp"
    cat >> "$tmp" <<'BLOCK'

# >>> odji-mods persist BEGIN (managed by odji_ctl.py install-persist)
# One self-healing start per boot; respects DISABLED and persist-off.
# Remove with: odji_ctl.py uninstall-persist --apply
if [ -f /data/local/tmp/odji/odji_agent.sh ] && [ ! -f /data/local/tmp/odji/persist-off ]; then
  ODJI_STATE_DIR=/data/local/tmp/odji ODJI_MODS_DIR=/vendor ODJI_LOADER=/vendor/libodji_loader.so \
    sh /data/local/tmp/odji/odji_agent.sh boot >> /data/local/tmp/odji/agent.log 2>&1
fi
# <<< odji-mods persist END
BLOCK
    if ! /system/bin/sh -n "$tmp" 2>/dev/null; then
        rm -f "$tmp"
        die "generated boot file failed 'sh -n'; nothing changed"
    fi
    cp -p "$tmp" "$BOOT_SH" || { rm -f "$tmp"; die "cannot write $BOOT_SH"; }
    rm -f "$tmp"
    log "install-persist: block appended to $BOOT_SH (backup $backup)"
    echo "installed: $BOOT_SH (backup: $backup)"
}

uninstall_persist() {
    dry=${1:-}
    if [ ! -f "$BOOT_SH" ]; then
        echo "nothing to do: $BOOT_SH missing"
        return 0
    fi
    if ! grep -q "$BLOCK_BEGIN" "$BOOT_SH" 2>/dev/null; then
        echo "not installed: no block in $BOOT_SH"
        return 0
    fi
    echo "will remove the delimited odji-mods block from $BOOT_SH"
    if [ "$dry" = "--dry-run" ]; then
        echo "DRY RUN: no write."
        return 0
    fi
    tmp="$STATE/boot-adb.sh.remove.$$"
    awk -v b="$BLOCK_BEGIN" -v e="$BLOCK_END" '
        index($0, b) { skip = 1; next }
        index($0, e) { skip = 0; next }
        !skip { print }
    ' "$BOOT_SH" > "$tmp" || { rm -f "$tmp"; die "cannot stage $tmp"; }
    if ! /system/bin/sh -n "$tmp" 2>/dev/null; then
        rm -f "$tmp"
        die "edited boot file failed 'sh -n'; nothing changed"
    fi
    cp -p "$tmp" "$BOOT_SH" || { rm -f "$tmp"; die "cannot write $BOOT_SH"; }
    rm -f "$tmp"
    log "uninstall-persist: block removed from $BOOT_SH"
    echo "removed: $BOOT_SH"
}

boot_once() {
    [ -f "$PERSIST_OFF" ] && { log "boot: persist-off present"; return 0; }
    bid=$(current_boot)
    last=$(cat "$BOOT_ID_FILE" 2>/dev/null || true)
    if [ "$bid" = "$last" ]; then
        log "boot: already handled for $bid"
        return 0
    fi
    if [ ! -s "$INTENT" ]; then
        log "boot: no intent file; leaving stock UI alone"
        return 0
    fi
    log "boot: handling $bid (domain=$(selinux_context))"
    if start_ui; then
        write_if_changed "$BOOT_ID_FILE" "$(printf '%s\n' "$bid")"
    else
        log "boot: start failed; rollback already requested stock"
    fi
}

cmd=${1:-status}
case $cmd in
    status)            status ;;
    reconcile)         reconcile ;;
    start)             start_ui ;;
    stop)              stop_ui ;;
    boot)              boot_once ;;
    install-persist)   install_persist "${2:-}" ;;
    uninstall-persist) uninstall_persist "${2:-}" ;;
    -h|--help|help)
        sed -n '2,40p' "$0" | sed 's/^# \{0,1\}//'
        ;;
    *)
        echo "unknown command: $cmd (try: status|reconcile|start|stop|boot|install-persist|uninstall-persist)" >&2
        exit 1
        ;;
esac
