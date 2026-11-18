#!/bin/sh
# Measure confirmed DCN flips and completed CPU copies into scanout.
# Usage: sh tools/rn_frame_rate.sh [seconds]
exec /usr/bin/perl -MTime::HiRes=clock_gettime,CLOCK_MONOTONIC,sleep - "$@" <<'PERL'
use strict;
use warnings;

my $seconds = shift // 3;
die "Usage: rn_frame_rate.sh [positive seconds]\n"
    if @ARGV || $seconds !~ /\A(?:\d+(?:\.\d*)?|\.\d+)\z/ || $seconds <= 0;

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
my $reset = grep { defined($first->{$_}) && (!defined($last->{$_}) || $last->{$_} < $first->{$_}) } qw(frames dcn-flips);
if ($reset || (defined($entry) && (!defined($current_entry) || $current_entry ne $entry))) {
    print "The scanout counter reset or disappeared during measurement.\n";
    exit 1;
}
my $elapsed = $end - $start;
my $copies = ($last->{frames} // 0) - ($first->{frames} // 0);
my $flips = ($last->{'dcn-flips'} // 0) - ($first->{'dcn-flips'} // 0);
if (defined $last->{'dcn-flips'}) {
    printf "%d confirmed DCN flips in %.3f s, %.2f flips/s\n", $flips, $elapsed, $flips / $elapsed;
}
if (defined $last->{frames}) {
    printf "%d completed scanout copies in %.3f s, %.2f copies/s\n", $copies, $elapsed, $copies / $elapsed;
    print "Copy throughput measures writes to scanout. Physical presentation requires separate validation.\n";
}
exit($copies || $flips ? 0 : 1);
PERL
