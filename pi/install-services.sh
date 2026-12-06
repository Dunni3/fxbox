#!/bin/bash
# Make the guitar FX box start by itself at boot (idempotent; safe to re-run).
# Run it on the Pi, from the checkout:
#
#   sudo bash pi/install-services.sh              install / update, enable, start what isn't running
#   sudo bash pi/install-services.sh --restart    the same, then restart all three (a short dropout)
#   sudo bash pi/install-services.sh --no-start   install and enable only; start nothing
#   sudo bash pi/install-services.sh --uninstall  stop, disable and remove the units
#
# Installs:
#   /etc/systemd/system/fxbox-jackd.service    JACK on the Pisound
#   /etc/systemd/system/fxbox-engine.service   fxengine, the guitar's signal path
#   /etc/systemd/system/fxbox-web.service      the web app on port 8080
#   /etc/default/fxbox-jackd                   jackd's flags (kept if it already exists)
#   /etc/default/fxbox-engine                  fxengine's flags (kept if it already exists)
#   /etc/systemd/logind.conf.d/fxbox-keep-ipc.conf   RemoveIPC=no (why: see below)
#
# Without --restart it never stops or restarts a running service, so it is safe
# to run while someone is playing. From the Mac: `make pi-services`.

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(dirname "$HERE")
UNITS="fxbox-jackd.service fxbox-engine.service fxbox-web.service"
UNIT_DIR=/etc/systemd/system
DEFAULTS="/etc/default/fxbox-jackd /etc/default/fxbox-engine"
LOGIND_DROPIN=/etc/systemd/logind.conf.d/fxbox-keep-ipc.conf
# The units in the repo are written for this user and checkout; another
# user or path is substituted at install time.
REPO_USER=ian
REPO_PATH=/home/ian/vibe-guitar

mode=start
while [ $# -gt 0 ]; do
    case $1 in
        --restart) mode=restart ;;
        --no-start) mode=none ;;
        --uninstall) mode=uninstall ;;
        -h|--help) sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

say() { echo "==> $*"; }
warn() { echo "warning: $*" >&2; }
die() { echo "error: $*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || die "run with sudo"

remove_ipc() {  # logind's effective RemoveIPC setting: "true", "false" or "" if unknown
    busctl get-property org.freedesktop.login1 /org/freedesktop/login1 \
        org.freedesktop.login1.Manager RemoveIPC 2>/dev/null | awk '{print $2}'
}

if [ "$mode" = uninstall ]; then
    # shellcheck disable=SC2086
    systemctl disable --now $UNITS 2>/dev/null || true
    for u in $UNITS; do rm -f "$UNIT_DIR/$u"; done
    rm -f "$LOGIND_DROPIN"
    systemctl daemon-reload
    systemctl kill -s HUP systemd-logind 2>/dev/null || true
    say "removed the three units and the logind drop-in (left $DEFAULTS in place)"
    exit 0
fi

# --- checks ---------------------------------------------------------------
for f in $UNITS fxbox-jackd.default fxbox-engine.default; do
    [ -f "$HERE/$f" ] || die "missing $HERE/$f (copy the whole pi/ directory)"
done
RUN_USER=$(stat -c %U "$REPO")
[ "$RUN_USER" != root ] || die "$REPO is owned by root; the services run as the checkout's owner"
[ -x /usr/bin/jackd ] || die "jackd is not installed: apt install jackd2"
[ -x /usr/bin/jack_wait ] || die "jack_wait is not installed: apt install jackd2"
[ -x "$REPO/build/fxengine" ] || die "$REPO/build/fxengine is missing: run 'make build' in $REPO"
[ -x "$REPO/build/fxrender" ] || die "$REPO/build/fxrender is missing: run 'make build' in $REPO"
[ -x "$REPO/.venv/bin/fx-web" ] || die "$REPO/.venv/bin/fx-web is missing: run 'uv sync --extra webapp' in $REPO"
[ -f "$REPO/presets/clean.json" ] || die "$REPO/presets/clean.json is missing"
id -nG "$RUN_USER" | tr ' ' '\n' | grep -qx audio ||
    die "user $RUN_USER is not in the 'audio' group, so jackd could not open the sound card: usermod -aG audio $RUN_USER"
[ -e /proc/asound/pisound ] || warn "no 'pisound' sound card right now; jackd will wait for it and retry"

# --- files ----------------------------------------------------------------
changed=""
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
for u in $UNITS; do
    sed -e "s|$REPO_PATH|$REPO|g" -e "s|^User=$REPO_USER\$|User=$RUN_USER|" "$HERE/$u" > "$tmp"
    if ! cmp -s "$tmp" "$UNIT_DIR/$u"; then
        install -m 644 "$tmp" "$UNIT_DIR/$u"
        changed="$changed $u"
    fi
done
if [ -n "$changed" ]; then say "installed:$changed"; else say "unit files already up to date"; fi

for d in $DEFAULTS; do
    if [ -f "$d" ]; then
        say "kept $d: $(grep -E '^[A-Z_]+=' "$d" | tr '\n' ' ')"
    else
        install -m 644 "$HERE/$(basename "$d").default" "$d"
        say "installed $d"
    fi
done

# logind's RemoveIPC (on by default) deletes every file a user owns in /dev/shm
# when that user's last login session ends. The services run as that user
# without a login session, so the first SSH logout would delete JACK's shared
# memory and server socket, the engine's control socket and the signal tap:
# audio keeps playing, but the web app loses the engine and no new JACK client
# can connect. Turn it off.
if [ ! -f "$LOGIND_DROPIN" ]; then
    mkdir -p "$(dirname "$LOGIND_DROPIN")"
    printf '# Installed by the guitar FX box (pi/install-services.sh): keep /dev/shm files of\n# services that run as a login user. See that script for why.\n[Login]\nRemoveIPC=no\n' > "$LOGIND_DROPIN"
    say "installed $LOGIND_DROPIN"
fi
if [ "$(remove_ipc)" != false ]; then
    systemctl kill -s HUP systemd-logind 2>/dev/null || true   # logind re-reads its config on SIGHUP
    sleep 1
fi
case "$(remove_ipc)" in
    false) say "logind RemoveIPC is off" ;;
    *) warn "logind still reports RemoveIPC on; it will be off after a reboot (or: systemctl restart systemd-logind)" ;;
esac

# The old template unit from before these existed (it was never installed by a script).
if compgen -G "$UNIT_DIR/guitar-fx-web@*.service" >/dev/null ||
   compgen -G "$UNIT_DIR/multi-user.target.wants/guitar-fx-web@*.service" >/dev/null; then
    say "removing the old guitar-fx-web@ unit"
    for l in "$UNIT_DIR"/multi-user.target.wants/guitar-fx-web@*.service; do
        [ -e "$l" ] || [ -L "$l" ] || continue
        systemctl disable --now "$(basename "$l")" 2>/dev/null || true
    done
    rm -f "$UNIT_DIR"/guitar-fx-web@.service
fi

systemctl daemon-reload
# shellcheck disable=SC2086
systemctl enable --quiet $UNITS
say "enabled for boot: $UNITS"

# --- start ----------------------------------------------------------------
# A copy started by hand (nohup) would hold the sound card, the JACK client
# name or port 8080, and the unit would fail in a loop next to it.
by_hand=""
for name in jackd fxengine fx-web; do
    for pid in $(pgrep -x "$name" || true); do
        grep -q 'fxbox-' "/proc/$pid/cgroup" 2>/dev/null || by_hand="$by_hand $name($pid)"
    done
done

case $mode in
    none)
        say "not starting anything (--no-start)" ;;
    *)
        if [ -n "$by_hand" ]; then
            warn "started by hand, not by systemd:$by_hand"
            warn "stop them by PID (kill PID; for fx-web: kill, wait 2 s, kill -9), then run this again."
            warn "The units are installed and enabled, so a reboot also sorts it out. Nothing was started."
            exit 3
        fi
        if [ "$mode" = restart ]; then
            say "restarting all three (short dropout)"
            # jackd first: the engine restarts with it (PartOf=).
            systemctl restart fxbox-jackd.service
            systemctl start fxbox-engine.service
            systemctl restart fxbox-web.service
        else
            # shellcheck disable=SC2086
            systemctl start $UNITS
            if [ -n "$changed" ]; then
                say "unit files changed; services that were already running keep the old settings until:"
                say "  sudo systemctl restart fxbox-jackd fxbox-web   (a short dropout)"
            fi
        fi ;;
esac

echo
# shellcheck disable=SC2086
systemctl --no-pager --lines=0 status $UNITS 2>/dev/null | grep -E '^●|^○|^×|Active:' || true
echo
say "status: systemctl status 'fxbox-*'    logs: journalctl -u fxbox-jackd -u fxbox-engine -u fxbox-web -f"
