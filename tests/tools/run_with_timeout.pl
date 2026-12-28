#!/usr/bin/env perl
# run_with_timeout.pl SECONDS COMMAND...: the command's status, or 128 and the number of the signal that ended it. One
# that takes longer is ended, with what else is in its process group, and the status is 124.
use strict;
use warnings;
use POSIX ();

my ($seconds, @command) = @ARGV;
my $pid = fork();
die "fork: $!\n" unless defined $pid;
if (!$pid) {
    # A session of its own has no terminal, so nothing in it can be stopped for reading from one.
    POSIX::setsid();
    no warnings 'exec';
    exec { $command[0] } @command or warn "$command[0]: $!\n";
    POSIX::_exit(127);
}
my $late = 0;
$SIG{ALRM} = sub { kill $late++ ? 'KILL' : 'TERM', -$pid; alarm 2; };
$SIG{$_} = sub { kill 'KILL', -$pid; exit 130 } for qw(INT TERM HUP);
alarm $seconds;
1 while waitpid($pid, 0) != $pid;
my $status = $?;
if ($late) {
    print STDERR "still running after $seconds seconds\n";
    exit 124;
}
exit($status & 127 ? 128 + ($status & 127) : $status >> 8);
