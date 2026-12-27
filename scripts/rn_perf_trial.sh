#!/bin/sh
# The live trial of the performance work: the new plug-in on the desktop of the card, with no automatic
# rollback and no reboot of the machine.
#
#   Legacy AIR only. Build with make mtl-legacy before this trial.
#   sudo sh scripts/rn_perf_trial.sh
#
# The steps, in this order, because each one needs the one before it:
#
#   1. the built plug-in is put into /Library/GPUBundles (the old one is kept in /Library/RedNavi/Backups);
#   2. the preflight of the Metal path runs for this boot and this bundle (it is the gate of the trial);
#   3. the direct scanout gate of a stale trial is taken away;
#   4. the display test starts with the recovery of the operator: the window server is started again with the
#      switches of CoreDisplay on, and nothing rolls back and nothing reboots the machine.
#
# The window server is killed in step 4, so the user logs in again. The desktop of the card comes up after the
# login, and the trial is left armed (the watchdog of the GPU desktop stays out of the way of a trial that is
# armed).
#
# The way back, if the desktop of the card does not come up: a deliberate reboot of the machine. The boot
# daemon of the GPU desktop stays out of the way because the off gate is there.
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
BUNDLE=$HERE/build/Release/RedNaviMTLDriver.bundle
READY=$HERE/build/Release/metal-preflight/ready
OFF=/Users/Shared/rednavi-off
DIRECT=/Users/Shared/rednavi-dcn-direct
STATE_FILE=/Users/Shared/rednavi-gpu-desktop-state
LOG=/Users/Shared/rednavi-live/perf-trial.log

[ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
[ -d "$BUNDLE" ] || { echo "the bundle is not built: $BUNDLE" >&2; exit 1; }

if [ -f "$BUNDLE/Contents/MacOS/librn_m2v.dylib" ] || [ -f /Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/MacOS/librn_m2v.dylib ]; then
    echo "Legacy AIR performance trial cannot stage or replace an rn-m2v installation." >&2
    exit 1
fi
if ! sh "$HERE/tools/rn_mtl_legacy_output.sh" check "$BUNDLE"; then
    echo "Select the legacy output explicitly with make mtl-legacy" >&2
    exit 1
fi

# The trial restarts the window server, and the session that asked for it is logged out with it. The work is
# given to launchd, which is not logged out.
if [ "${RN_PERF_TRIAL_JOB:-0}" != 1 ]; then
    PLIST=/private/var/tmp/rn-perf-trial.plist
    mkdir -p /Users/Shared/rednavi-live
    cat > "$PLIST" <<PLISTEOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>org.rednavi.perf-trial</string>
<key>ProgramArguments</key><array><string>/bin/sh</string><string>$HERE/scripts/rn_perf_trial.sh</string></array>
<key>EnvironmentVariables</key><dict><key>RN_PERF_TRIAL_JOB</key><string>1</string><key>RN_TRIAL_TRACE</key><string>${RN_TRIAL_TRACE:-0}</string></dict>
<key>RunAtLoad</key><true/>
<key>StandardOutPath</key><string>$LOG</string>
<key>StandardErrorPath</key><string>$LOG</string>
</dict></plist>
PLISTEOF
    # A job of an earlier run is still loaded (launchd keeps it until it is booted out): it is taken out of the way first,
    # otherwise the bootstrap fails with "Bootstrap failed: 5: Input/output error".
    launchctl bootout system/org.rednavi.perf-trial 2>/dev/null || true
    launchctl bootstrap system "$PLIST"
    echo "the trial runs as a job of launchd; its log is $LOG"
    exit 0
fi

echo '== 1. the plug-in is put in place =='
sh "$HERE/scripts/rn_stage_mtl_bundle.sh" "$BUNDLE"

echo '== 2. the preflight of the Metal path =='
# The ready file is the certificate of the preflight: the boot it was made for and the manifest of the bundle it was made with. When it is
# the certificate of this boot and of the bundle that is installed, the preflight is not run again: a run of it is at the mercy of what else
# the card is doing (the pressure tests want memory that the desktop may be holding), and the certificate says the same thing.
BOOT=$(/usr/sbin/sysctl -n kern.bootsessionuuid)
INSTALLED=$(sh "$HERE/scripts/rn_test_display.sh" metal-manifest /Library/GPUBundles/RedNaviMTLDriver.bundle 2>/dev/null || true)
if [ -f "$READY" ] && [ -n "$BOOT" ] && [ -n "$INSTALLED" ] &&
   [ "$(sed -n '1p' "$READY")" = "$BOOT" ] && [ "$(sed -n '2,4p' "$READY")" = "$INSTALLED" ]; then
    echo "the preflight of this boot and of the installed bundle has passed: $READY"
else
rm -f "$READY"
# The preflight runs as the user of the console: it writes into the build tree and it opens the card as that user does.
# macOS has no su -s and no su -c (its su is "su [-] [-flm] [login [args]]"), so the user is switched with sudo, which asks
# no password when the caller is root. launchctl asuser puts the work in the session of the user, not in the one of root.
RUN_USER=${SUDO_USER:-$(stat -f%Su /dev/console)}
RUN_UID=$(id -u "$RUN_USER")
echo "the preflight runs as $RUN_USER (uid $RUN_UID)"
launchctl asuser "$RUN_UID" sudo -u "$RUN_USER" /bin/sh -c "cd '$HERE' && sh scripts/rn_metal_preflight.sh build/Release" | tail -20
[ -f "$READY" ] || { echo 'the preflight did not pass: the trial is not started.' >&2; exit 1; }
echo "the preflight passed: $READY"
fi

echo '== 3. the gate of a stale trial is taken away =='
if [ -e "$DIRECT" ]; then
    trial=$(cat "$DIRECT" 2>/dev/null || true)
    echo "the direct scanout gate names $trial"
    rm -f "$DIRECT"
fi
[ -e "$OFF" ] && echo 'the off gate is there: the trial moves it away'

echo '== 4. the display test starts =='
# Pipeline tracing is opt-in (RN_TRIAL_TRACE=1): per-stage trace writes add measurable overhead on desktop frames.
# When enabled, WindowServer (_windowserver) writes the log under /private/tmp.
if [ "${RN_TRIAL_TRACE:-0}" = 1 ]; then
    launchctl setenv RN_PROFILE_PIPELINE 1
    launchctl setenv RN_PROFILE_TRACE_FILE /private/tmp/rednavi-pipeline.log
    rm -f /private/tmp/rednavi-pipeline.log
else
    launchctl unsetenv RN_PROFILE_PIPELINE
    launchctl unsetenv RN_PROFILE_TRACE_FILE
fi
# A watcher of another trial is taken out of the way: the rollback of a trial that is not ours reboots the machine.
for label in $(launchctl list 2>/dev/null | awk '$3 ~ /^local.rednavi.display-test/ {print $3}'); do
    echo "the watcher of the trial $label is taken out of the way"
    launchctl bootout "system/$label" 2>/dev/null || true
done
# The recovery is manual: the watcher of the trial rolls nothing back and reboots nothing. The watchdog of the
# GPU desktop stays out of the way of an armed trial.
state=$(sh "$HERE/scripts/rn_test_display.sh" start-direct "$READY" manual | tee /tmp/rn-perf-trial.txt | sed -n 's/^Test state: //p' | tail -1)
[ -n "$state" ] || { echo 'the display test did not start.' >&2; exit 1; }
echo "$state" > "$STATE_FILE"

echo
echo 'The window server is started again: log in again.'
echo 'Then, in this session:'
echo "  sh scripts/rn_gpu_desktop.sh accept $state"
echo 'and the measurement of the desktop:'
echo '  sh scripts/rn_desktop_trace.sh 30 /private/tmp/rednavi-pipeline.log'
echo 'The way back, if the desktop of the card does not come up: a deliberate reboot of the machine.'
