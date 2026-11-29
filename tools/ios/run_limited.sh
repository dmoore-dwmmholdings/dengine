#!/usr/bin/env bash
# run_limited.sh: run a command under a hard time limit (DENG-890). macOS has no timeout(1).
#
#   tools/ios/run_limited.sh <seconds> <command> [args...]
#
# Runs <command> in its own process group. When it has not exited after <seconds>, the group
# gets TERM, then KILL after 5 s, and the script prints "run_limited: <command> did not finish
# in <seconds> s" and exits 124. Otherwise it exits with the command's status.
set -uo pipefail
if [[ $# -lt 2 || ! "$1" =~ ^[0-9]+$ ]]; then
    echo "usage: run_limited.sh <seconds> <command> [args...]" >&2
    exit 2
fi
exec perl -e '
    my $limit = shift;
    my $pid = fork();
    die "run_limited: fork: $!\n" unless defined $pid;
    if ($pid == 0) { setpgrp(0, 0); exec { $ARGV[0] } @ARGV or die "run_limited: $ARGV[0]: $!\n"; }
    local $SIG{ALRM} = sub {
        kill "TERM", -$pid; sleep 5; kill "KILL", -$pid; waitpid($pid, 0);
        print STDERR "run_limited: $ARGV[0] did not finish in $limit s\n";
        exit 124;
    };
    for my $s (qw(INT TERM)) { $SIG{$s} = sub { kill "TERM", -$pid; waitpid($pid, 0); exit 130; }; }
    alarm $limit;
    waitpid($pid, 0);
    alarm 0;
    exit($? & 127 ? 128 + ($? & 127) : $? >> 8);
' "$@"
