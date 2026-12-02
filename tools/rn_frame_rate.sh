#!/bin/sh
# Measure confirmed DCN flips and completed CPU copies into scanout.
# Usage: sh tools/rn_frame_rate.sh [seconds]
# Set RN_REQUIRE_DCN_ASYNC=1 to require triple-buffered flips and hardware VBL samples.
# Compare a matched run with RN_DCN_MIN_FLIPS_PER_SEC and RN_DCN_MAX_COPY_PERCENT.
exec /usr/bin/perl -MTime::HiRes=clock_gettime,CLOCK_MONOTONIC,sleep - "$@" <<'PERL'
use strict;
use warnings;

my $seconds = shift // 3;
my $require_async = ($ENV{RN_REQUIRE_DCN_ASYNC} // '0') eq '1';
my $min_rate = $ENV{RN_DCN_MIN_FLIPS_PER_SEC};
my $max_copies = $ENV{RN_DCN_MAX_COPY_PERCENT};
die "Usage: rn_frame_rate.sh [positive seconds]\n"
    if @ARGV || $seconds !~ /\A(?:\d+(?:\.\d*)?|\.\d+)\z/ || $seconds <= 0;
for my $limit ($min_rate, $max_copies) {
    die "DCN performance limits must be non-negative numbers.\n"
        if defined($limit) && $limit !~ /\A(?:\d+(?:\.\d*)?|\.\d+)\z/;
}
die "RN_DCN_MAX_COPY_PERCENT must be at most 100.\n" if defined($max_copies) && $max_copies > 100;

sub sample {
    my $start = clock_gettime(CLOCK_MONOTONIC);
    open my $registry, '-|', 'ioreg', '-rn', 'RedNaviAccel2', '-d1', '-l', '-w0'
        or die "Could not run ioreg: $!\n";
    my (%counts, $entry);
    while (<$registry>) {
        $entry = $1 if !defined($entry) && /\bid (0x[0-9a-f]+),/;
        $counts{$1} = $2 if /"rednavi-accel2-(dcn-flips|frames|begun|validated|submitted|performed)" = (\d+)\s*$/;
    }
    close $registry or die "ioreg could not read RedNaviAccel2\n";
    # Accel2 counts requests accepted by DCN. In async mode use the probe's
    # separate latch counter to measure frames the hardware actually took.
    if (open my $probe, '-|', 'ioreg', '-rn', 'RedNaviProbe', '-d1', '-l', '-w0') {
        while (<$probe>) {
            next unless /"navi33-scan-takeover" = /;
            if (/"async"\s*=\s*(\d+)(?:[,}])/) {
                $counts{'dcn-async'} = $1;
                $counts{'dcn-latched'} = $1 if /"latched"\s*=\s*(\d+)/;
                $counts{'dcn-slots'} = $1 if /"own_count"\s*=\s*(\d+)/;
            }
            while (/"(lease_misses|unknown_destinations|reused_flips|present_misses|async_fallbacks)"\s*=\s*(\d+)/g) {
                $counts{$1} = $2;
            }
        }
        close $probe;
    }
    if ($require_async && open my $fb, '-|', 'ioreg', '-rn', 'AMDRedNaviFB', '-d1', '-l', '-w0') {
        while (<$fb>) {
            $counts{$1} = $2 if /"rednavi-vbl-(callbacks|hardware-samples)"\s*=\s*(\d+)\s*$/;
        }
        close $fb;
    }
    my $end = clock_gettime(CLOCK_MONOTONIC);
    return (($start + $end) / 2, $entry, \%counts);
}

my ($start, $entry, $first) = sample();
sleep($seconds);
my ($end, $current_entry, $last) = sample();
if (!defined($last->{frames}) && !defined($last->{'dcn-flips'}) &&
    !defined($first->{frames}) && !defined($first->{'dcn-flips'})) {
    printf "No completed WindowServer scanout copy or DCN flip in %.3f s.\n", $end - $start;
    print "$_: $last->{$_}\n" for grep { defined $last->{$_} } qw(begun validated submitted performed);
    exit 1;
}
my $reset = grep { defined($first->{$_}) && (!defined($last->{$_}) || $last->{$_} < $first->{$_}) } qw(frames dcn-flips dcn-latched);
if ($reset || (defined($entry) && (!defined($current_entry) || $current_entry ne $entry))) {
    print "The scanout counter reset or disappeared during measurement.\n";
    exit 1;
}
my $elapsed = $end - $start;
my $copies = ($last->{frames} // 0) - ($first->{frames} // 0);
my $flip_key = defined($last->{'dcn-latched'}) ? 'dcn-latched' : 'dcn-flips';
my $flips = ($last->{$flip_key} // 0) - ($first->{$flip_key} // 0);
if (defined $last->{$flip_key}) {
    printf "%d confirmed DCN flips in %.3f s, %.2f flips/s\n", $flips, $elapsed, $flips / $elapsed;
}
if (defined $last->{frames}) {
    printf "%d completed scanout copies in %.3f s, %.2f copies/s\n", $copies, $elapsed, $copies / $elapsed;
    print "Copy throughput measures writes to scanout. Physical presentation requires separate validation.\n";
}
for my $counter (qw(lease_misses unknown_destinations reused_flips present_misses async_fallbacks)) {
    next unless defined($first->{$counter}) && defined($last->{$counter});
    printf "%s: %d\n", $counter, $last->{$counter} - $first->{$counter};
}
if ($require_async) {
    my $callbacks = ($last->{callbacks} // 0) - ($first->{callbacks} // 0);
    my $hardware_samples = ($last->{'hardware-samples'} // 0) - ($first->{'hardware-samples'} // 0);
    printf "%d VBL callbacks and %d hardware phase samples\n", $callbacks, $hardware_samples;
    if (($last->{async_fallbacks} // 0) > ($first->{async_fallbacks} // 0) ||
        (($last->{async_fallbacks} // 0) > 0 && !($last->{'dcn-async'} // 0))) {
        print "The driver switched to synchronous flips after repeated presentation misses.\n";
        exit 1;
    }
    if ($flip_key ne 'dcn-latched' || !defined($first->{'dcn-latched'}) ||
        !($first->{'dcn-async'} // 0) || !($last->{'dcn-async'} // 0) ||
        ($first->{'dcn-slots'} // 0) != 3 || ($last->{'dcn-slots'} // 0) != 3 ||
        $flips <= 0 || $callbacks <= 0 || $hardware_samples <= 0) {
        print "Triple-buffered flips and hardware VBL activity were required.\n";
        exit 1;
    }
}
if (defined($min_rate) && $flips / $elapsed < $min_rate) {
    printf "DCN flips/s fell below the required %.2f.\n", $min_rate;
    exit 1;
}
if (defined($max_copies) && $flips + $copies > 0) {
    my $copy_percent = 100 * $copies / ($flips + $copies);
    if ($copy_percent > $max_copies) {
        printf "Scanout copies were %.1f%% of flips plus copies; the limit was %.1f%%.\n", $copy_percent, $max_copies;
        exit 1;
    }
}
exit($copies || $flips ? 0 : 1);
PERL
