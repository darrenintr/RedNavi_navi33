#!/bin/sh
# The desktop of the card, from the boot.
#
# The window server decides once, at its own start, whether the display of the card is the one of the machine: when the accelerator of the
# card registers after the window server has started, the display is not ours and the desktop is the software one. The accelerator registers
# after the boot (the boot-arg rednavi_accel2_delay), so the desktop of the boot is the software one and the switch to the card is a second
# start of the window server.
#
# This runs as root from com.rednavi.gpu-desktop-boot. After the accelerator registers, verify that the installed RADV can submit and
# complete work before switching CoreDisplay and restarting WindowServer.
#
# The way back is the file /Users/Shared/rednavi-off: while that file is there, this does nothing at all. The file is read by the plug-in at
# the start of every process, and it can be made over SSH without a password.
set -eu

LOG=${RN_BOOT_GPU_LOG:-/Users/Shared/rednavi-live/boot-gpu.log}
DOMAIN=${RN_BOOT_GPU_DOMAIN:-/Library/Preferences/com.apple.CoreDisplay}
OFF_GATE=${RN_BOOT_GPU_OFF_GATE:-/Users/Shared/rednavi-off}
DIRECT_GATE=${RN_BOOT_GPU_DIRECT_GATE:-/Users/Shared/rednavi-dcn-direct}
FAILED_GATE=${RN_BOOT_GPU_FAILED_GATE:-/Users/Shared/rednavi-boot-failed}
STATE_FILE=${RN_BOOT_GPU_STATE_FILE:-/Users/Shared/rednavi-gpu-desktop-state}
REQUESTED_LOG=${RN_BOOT_GPU_REQUESTED_LOG:-/Users/Shared/rednavi-live/windowserver-restarts-requested}
HERE=$(cd "$(dirname "$0")" && pwd)
SELFTEST=${RN_BOOT_GPU_SELFTEST:-$HERE/../build/Release/rn_mtl_selftest}
RADV=${RN_BOOT_GPU_RADV:-/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk}
SWITCHES="enableWSAA enableWSAA_onAMD useIOP useIOP_onAMD useMetal"
LIMIT=${RN_BOOT_GPU_LIMIT:-600}
POLL=${RN_BOOT_GPU_POLL:-1}
LW_PRE_WAIT=${RN_BOOT_GPU_LW_PRE_WAIT:-10}
LW_SETTLE=${RN_BOOT_GPU_LW_SETTLE:-1}
WS_RESPAWN_WAIT=${RN_BOOT_GPU_WS_RESPAWN_WAIT:-15}
LW_RESTART_WAIT=${RN_BOOT_GPU_LW_RESTART_WAIT:-6}
LW_RESPAWN_WAIT=${RN_BOOT_GPU_LW_RESPAWN_WAIT:-10}
CONFIRM_ITER=${RN_BOOT_GPU_CONFIRM_ITER:-30}
CONFIRM_PRE_SLEEP=${RN_BOOT_GPU_CONFIRM_PRE_SLEEP:-2}
CONFIRM_SPAN_SLEEP=${RN_BOOT_GPU_CONFIRM_SPAN_SLEEP:-3}

DEFAULTS=${RN_BOOT_GPU_DEFAULTS:-/usr/bin/defaults}
IOREG=${RN_BOOT_GPU_IOREG:-/usr/sbin/ioreg}
SYSCTL=${RN_BOOT_GPU_SYSCTL:-/usr/sbin/sysctl}
KMUTIL=${RN_BOOT_GPU_KMUTIL:-/usr/bin/kmutil}
PERL=${RN_BOOT_GPU_PERL:-/usr/bin/perl}
PGREP=${RN_BOOT_GPU_PGREP:-/usr/bin/pgrep}
PS=${RN_BOOT_GPU_PS:-/bin/ps}
KILL=${RN_BOOT_GPU_KILL:-/bin/kill}
KILLALL=${RN_BOOT_GPU_KILLALL:-/usr/bin/killall}
SYNC=${RN_BOOT_GPU_SYNC:-/bin/sync}
SLEEP=${RN_BOOT_GPU_SLEEP:-/bin/sleep}

safe_parent_ok() {
    dir=$(dirname "$1")
    if [ ! -e "$dir" ] && [ ! -L "$dir" ]; then
        mkdir -p -m 0755 "$dir" 2>/dev/null || return 1
    fi
    "$PERL" -e '
        use strict;
        my ($d) = @ARGV;
        my @st = lstat($d) or exit 1;
        exit 1 if -l _ || !-d _;
        exit 0;
    ' "$dir"
}

safe_append() {
    path=$1
    shift
    safe_parent_ok "$path" || return 1
    "$PERL" -e '
        use strict;
        use Fcntl qw(O_WRONLY O_CREAT O_APPEND O_NOFOLLOW);
        my ($p, $msg) = @ARGV;
        my $fd;
        sysopen($fd, $p, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644) or exit 1;
        my @st = stat($fd) or exit 1;
        if (!-f _ || $st[4] != $> || ($st[2] & 0022) != 0) {
            close($fd);
            exit 1;
        }
        chmod(0644, $fd);
        print {$fd} $msg, "\n";
        close($fd) or exit 1;
    ' "$path" "$*" 2>/dev/null || true
}

safe_write_state() {
    path=$1
    content=$2
    safe_parent_ok "$path" || return 1
    "$PERL" -e '
        use strict;
        use Fcntl qw(O_WRONLY O_CREAT O_EXCL O_NOFOLLOW);
        my ($p, $body) = @ARGV;
        if (my @dst = lstat($p)) {
            exit 1 if -l _ || !-f _ || $dst[4] != $> || ($dst[2] & 0022) != 0;
        }
        my $tmp = "$p.$$." . int(rand(1000000)) . ".tmp";
        my $fd;
        sysopen($fd, $tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644) or exit 1;
        chmod(0644, $fd);
        my $ok = (print {$fd} $body, "\n") && close($fd);
        if (!$ok) {
            unlink($tmp);
            exit 1;
        }
        if (my @dst2 = lstat($p)) {
            if (-l _ || !-f _ || $dst2[4] != $> || ($dst2[2] & 0022) != 0) {
                unlink($tmp);
                exit 1;
            }
        }
        if (!rename($tmp, $p)) {
            unlink($tmp);
            exit 1;
        }
        exit 0;
    ' "$path" "$content" 2>/dev/null
}

safe_read_reason() {
    "$PERL" -e '
        use strict;
        use Fcntl qw(O_RDONLY O_NOFOLLOW);
        my ($p) = @ARGV;
        my $fd;
        if (!sysopen($fd, $p, O_RDONLY | O_NOFOLLOW)) {
            print "untrusted gate file";
            exit 0;
        }
        my @st = stat($fd);
        if (!@st || !-f _ || ($st[2] & 0022) != 0 || $st[7] > 4096) {
            close($fd);
            print "untrusted gate file";
            exit 0;
        }
        my $buf = "";
        read($fd, $buf, 256);
        close($fd);
        $buf =~ s/[\r\n]+/ /g;
        $buf =~ s/[^\x20-\x7e]/ /g;
        $buf =~ s/^\s+|\s+$//g;
        print($buf ne "" ? $buf : "unknown");
    ' "$1" 2>/dev/null || printf '%s' 'unknown'
}

safe_remove_regular_file() {
    if [ ! -L "$1" ] && [ -f "$1" ]; then
        rm -f "$1"
    fi
}

is_safe_file() {
    "$PERL" -e '
        use strict;
        my ($p, $need_x) = @ARGV;
        my @st = lstat($p) or exit 1;
        exit 1 if -l _ || !-f _ || ($st[2] & 0022) != 0;
        exit 1 if $need_x ? !-x _ : !-r _;
        exit 0;
    ' "$1" "$2" 2>/dev/null
}

say() { safe_append "$LOG" "$(date '+%Y-%m-%d %H:%M:%S') $*"; }

switches_write() {
    for key in $SWITCHES; do
        "$DEFAULTS" write "$DOMAIN" "$key" -bool "$1"
    done
}

# The accelerator of the card is ready when its service is registered and the kext has finished the work it does after the registration. The
# node of an accelerator whose service is not registered yet has no 'registered' flag, and the property of the display test is published at
# the end of that work when the boot-arg rednavi_accel2_force_ready=1 is there. The readiness of the display (rednavi-accel2-display-ready)
# is not used here: it is published when a frame has reached the scanout, and no frame reaches the scanout while the desktop is the software
# one, so waiting for it waits for ever.
accelerator_ready() {
    registry=$("$IOREG" -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null)
    printf '%s\n' "$registry" | /usr/bin/grep -q '^+-o RedNaviAccel2 .*<class RedNaviAccel2,.* registered, matched, active,' || return 1
    if "$SYSCTL" -n kern.bootargs | /usr/bin/grep -Eq '(^| )rednavi_accel2_force_ready=1( |$)'; then
        printf '%s\n' "$registry" | /usr/bin/grep -q '"rednavi-accel2-display-test-requested" = Yes' || return 1
    fi
}

# The number of the confirmed flips of the display of the card. It only moves while the desktop of the card runs.
flips() {
    "$IOREG" -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null \
        | /usr/bin/sed -n 's/.*"rednavi-accel2-dcn-flips" = \([0-9]*\).*/\1/p' | /usr/bin/head -1
}

record_gpu_state() {
    out=$("$KMUTIL" showloaded 2>/dev/null | /usr/bin/grep -i 'org\.rednavi\.' || true)
    [ -z "$out" ] || safe_append "$LOG" "$out"
    out=$("$IOREG" -rn RedNaviProbe -d1 -l -w0 2>/dev/null \
        | /usr/bin/grep -E 'rednavi-dcn-direct-capable|navi33-vm|navi33-native' || true)
    [ -z "$out" ] || safe_append "$LOG" "$out"
}

software_path() {
    switches_write false
    safe_remove_regular_file "$DIRECT_GATE"
}

windowserver_pid() {
    "$PGREP" -x WindowServer 2>/dev/null | /usr/bin/head -1 || true
}

loginwindow_pid() {
    "$PGREP" -x loginwindow 2>/dev/null | /usr/bin/head -1 || true
}

securityagent_pids() {
    "$PGREP" -x SecurityAgent 2>/dev/null | /usr/bin/tr '\n' ' ' || true
}

pid_uid() {
    "$PS" -o uid= -p "$1" 2>/dev/null | /usr/bin/tr -d ' ' || true
}

# Wait for the initial boot loginwindow to finish prepareForSession and arm its
# WindowServerExited handler before killing WindowServer. On a cold boot after
# sitting powered off, cold caches delay loginwindow's early startup past the ~1 s
# selftest; killing WindowServer mid-init leaves loginwindow alive on a dead Mach
# port and the replacement WindowServer showing only a black screen and cursor.
# SecurityAgent spawns once loginwindow enters StartedAuthCopy (after prepareForSession).
wait_for_initial_loginwindow() {
    w=0
    while [ "$w" -lt "$LW_PRE_WAIT" ]; do
        lw=$(loginwindow_pid)
        if [ -n "$lw" ]; then
            lw_uid=$(pid_uid "$lw")
            if [ -n "$lw_uid" ] && [ "$lw_uid" != "0" ]; then
                return 0
            fi
            sa=$(securityagent_pids)
            case "$sa" in
                *[0-9]*)
                    if [ "$LW_SETTLE" -gt 0 ]; then
                        "$SLEEP" "$LW_SETTLE"
                    fi
                    return 0
                    ;;
            esac
        fi
        "$SLEEP" "$POLL"
        w=$((w + 1))
    done
    say "initial loginwindow did not spawn SecurityAgent within ${LW_PRE_WAIT} s; proceeding with switch"
}

wait_for_replacement_windowserver() {
    old_ws_id=$1
    w=0
    while [ "$w" -lt "$WS_RESPAWN_WAIT" ]; do
        "$SLEEP" "$POLL"
        cur_ws=$(windowserver_pid)
        if [ -n "$cur_ws" ] && [ "$cur_ws" != "$old_ws_id" ]; then
            printf '%s\n' "$cur_ws"
            return 0
        fi
        w=$((w + 1))
    done
    return 1
}

# Verify that loginwindow actually restarted onto the replacement WindowServer.
# If the old root-owned boot loginwindow missed WindowServerExited, recycle it so
# logind/launchd immediately spawns a fresh loginwindow attached to the new WindowServer.
ensure_loginwindow_restarted() {
    old_lw_id=$1
    if [ -z "$old_lw_id" ]; then
        w=0
        while [ "$w" -lt "$LW_RESPAWN_WAIT" ]; do
            cur_lw=$(loginwindow_pid)
            if [ -n "$cur_lw" ]; then
                say "loginwindow started ($cur_lw)"
                return 0
            fi
            "$SLEEP" "$POLL"
            w=$((w + 1))
        done
        say "loginwindow did not start within ${LW_RESPAWN_WAIT} s"
        return 1
    fi

    w=0
    while [ "$w" -lt "$LW_RESTART_WAIT" ]; do
        cur_lw=$(loginwindow_pid)
        if [ -n "$cur_lw" ] && [ "$cur_lw" != "$old_lw_id" ]; then
            say "loginwindow restarted cleanly ($old_lw_id -> $cur_lw)"
            return 0
        fi
        "$SLEEP" "$POLL"
        w=$((w + 1))
    done

    if "$KILL" -0 "$old_lw_id" 2>/dev/null; then
        lw_uid=$(pid_uid "$old_lw_id")
        if [ "$lw_uid" = "0" ]; then
            stale_sa=$(securityagent_pids)
            flips_now=$(flips)
            case "$flips_now" in
                ''|*[!0-9]*) ;;
                *) flips_before=$flips_now ;;
            esac
            say "loginwindow ($old_lw_id) stayed alive after WindowServer restart: recycling orphaned loginwindow"
            "$KILL" -9 "$old_lw_id" 2>/dev/null || true
            for sa_pid in $stale_sa; do
                "$KILL" -9 "$sa_pid" 2>/dev/null || true
            done
        else
            say "loginwindow ($old_lw_id) is owned by uid ${lw_uid:-?}: not force-killing"
            return 0
        fi
    fi

    w=0
    while [ "$w" -lt "$LW_RESPAWN_WAIT" ]; do
        "$SLEEP" "$POLL"
        cur_lw=$(loginwindow_pid)
        if [ -n "$cur_lw" ] && [ "$cur_lw" != "$old_lw_id" ]; then
            say "loginwindow recovered ($old_lw_id -> $cur_lw)"
            return 0
        fi
        w=$((w + 1))
    done
    say "loginwindow ($old_lw_id) did not respawn within ${LW_RESPAWN_WAIT} s"
    return 1
}

if [ -e "$FAILED_GATE" ] || [ -L "$FAILED_GATE" ]; then
    software_path
    say "the previous GPU desktop switch did not complete ($(safe_read_reason "$FAILED_GATE")): the software desktop stays"
    exit 0
fi

if [ -e "$OFF_GATE" ] || [ -L "$OFF_GATE" ]; then
    software_path
    say 'the off gate is there: the software desktop is wanted, nothing is done'
    exit 0
fi

# A software boot with no direct-scanout state starts with the CoreDisplay switches off.
if [ ! -e "$DIRECT_GATE" ] && [ ! -L "$DIRECT_GATE" ]; then
    switches_write false
fi

# The accelerator of the card: it registers itself and publishes that it is done.
i=0
ready=0
while [ "$i" -lt "$LIMIT" ]; do
    if accelerator_ready; then
        ready=1
        break
    fi
    "$SLEEP" "$POLL"
    i=$((i + 1))
done
if [ "$ready" != 1 ]; then
    software_path
    say "the accelerator of the card did not register in $LIMIT s: the software desktop stays"
    exit 0
fi
say 'the accelerator of the card is there'

# Is the desktop of the card already up? The counter of the confirmed flips grows when it is. The daemon is then done: it must not
# start the window server again, because that would log the user out of a desktop that is already the one of the card.
a=$(flips)
if [ -n "$a" ]; then
    "$SLEEP" "$CONFIRM_SPAN_SLEEP"
    b=$(flips)
    if [ -n "$b" ] && [ "$b" -gt "$a" ]; then
        say "the desktop of the card is already up ($a to $b flips): the window server is left alone"
        exit 0
    fi
fi

# Clear the direct-scanout gate left by an earlier boot before probing the new session.
software_path
record_gpu_state
if ! "$IOREG" -rn RedNaviProbe -d1 -l -w0 2>/dev/null \
    | /usr/bin/grep -q '"rednavi-dcn-direct-capable" = Yes'; then
    say 'the probe does not offer direct scanout: the software desktop stays'
    exit 0
fi
if ! is_safe_file "$SELFTEST" 1 || ! is_safe_file "$RADV/libvulkan_radeon.dylib" 0; then
    say 'the RADV self-test or installed ICD is missing or untrusted: the software desktop stays'
    exit 0
fi
selftest_rc=0
selftest_out=$("$PERL" -e 'alarm 20; exec @ARGV or die $!;' "$SELFTEST" "$RADV" 2>&1) || selftest_rc=$?
[ -z "$selftest_out" ] || safe_append "$LOG" "$selftest_out"
if [ "$selftest_rc" -ne 0 ]; then
    say 'the installed RADV did not complete a compute dispatch: the software desktop stays'
    record_gpu_state
    exit 0
fi
[ ! -e "$OFF_GATE" ] && [ ! -L "$OFF_GATE" ] || exit 0

wait_for_initial_loginwindow
[ ! -e "$OFF_GATE" ] && [ ! -L "$OFF_GATE" ] || exit 0

flips_before=$(flips)
case "$flips_before" in
    ''|*[!0-9]*) flips_before=0 ;;
esac
old_ws=$(windowserver_pid)
old_lw=$(loginwindow_pid)

# Persist the attempt before changing settings. A forced reboot can interrupt this process before the timeout handler runs.
if ! safe_write_state "$FAILED_GATE" 'WindowServer did not confirm GPU flips'; then
    software_path
    say 'refusing unsafe failed-gate path: the software desktop stays'
    exit 0
fi
"$SYNC"
switches_write true

# the direct scanout of the card
if ! safe_write_state "$DIRECT_GATE" "$STATE_FILE"; then
    software_path
    safe_remove_regular_file "$FAILED_GATE"
    say 'refusing unsafe direct-gate path: the software desktop stays'
    exit 0
fi

# the window server starts again and finds the accelerator there: the display is ours
say "the window server starts again with the card driving the display (WindowServer=${old_ws:-none}, loginwindow=${old_lw:-none})"
safe_append "$REQUESTED_LOG" "$(date +%s) boot GPU desktop switch"
"$KILLALL" -9 WindowServer || true

new_ws=$(wait_for_replacement_windowserver "$old_ws" || true)
if [ -n "$new_ws" ]; then
    say "replacement WindowServer started ($new_ws)"
else
    say "replacement WindowServer did not appear within ${WS_RESPAWN_WAIT} s"
fi

lw_ok=0
if ensure_loginwindow_restarted "$old_lw"; then
    lw_ok=1
fi

# what the switch did: the counter of the flips grows when the desktop of the card runs
i=0
up=0
ws_b=
cur_lw=
while [ "$i" -lt "$CONFIRM_ITER" ]; do
    "$SLEEP" "$CONFIRM_PRE_SLEEP"
    ws_a=$(windowserver_pid)
    a=$(flips)
    "$SLEEP" "$CONFIRM_SPAN_SLEEP"
    ws_b=$(windowserver_pid)
    b=$(flips)
    cur_lw=$(loginwindow_pid)
    case "$a" in ''|*[!0-9]*) a= ;; esac
    case "$b" in ''|*[!0-9]*) b= ;; esac
    if [ "$lw_ok" != 1 ] && [ -n "$cur_lw" ] && [ "$cur_lw" != "$old_lw" ]; then
        lw_ok=1
        say "loginwindow attached ($cur_lw)"
    fi
    if [ -n "$ws_a" ] && [ "$ws_a" = "$ws_b" ] && [ "$ws_b" != "$old_ws" ] && [ "$lw_ok" = 1 ]; then
        if [ -n "$a" ] && [ -n "$b" ] && [ "$b" -gt "$a" ]; then
            up=1
            break
        fi
        if [ -n "$b" ] && [ "$b" -gt "$flips_before" ]; then
            up=1
            break
        fi
    fi
    i=$((i + 1))
done
if [ "$up" = 1 ]; then
    safe_remove_regular_file "$FAILED_GATE"
    say "the desktop of the card is up (${a:-$flips_before} to $b flips; WindowServer=$ws_b, loginwindow=${cur_lw:-none})"
    exit 0
fi

# A shutdown with the accelerator still attached can stall. Leave software recovery armed for the next boot.
say 'the display of the card did not come up: the next boot stays on the software desktop'
software_path
"$SYNC"
