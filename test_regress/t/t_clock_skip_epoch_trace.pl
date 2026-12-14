#!/usr/bin/env perl
if (!$::Driver) { use FindBin; exec("$FindBin::Bin/bootstrap.pl", @ARGV, $0); die; }
# DESCRIPTION: Verilator: Test ownership-closed NBA epoch skipping (-fclock-skip-epoch)
# Copyright 2026 Etienne Cimon
# SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0

scenarios(vlt => 1);

$Self->{sim_time} = 40000;

compile(
    verilator_flags2 => ["--stats", "--debug-check", "-fclock-skip-epoch", "--trace"],
    );

file_grep($Self->{stats}, qr/Optimizations, Clock skip epoch groups\s+[1-9]\d*/);
file_grep($Self->{stats}, qr/Optimizations, Clock skip epoch scopes\s+[1-9]\d*/);
file_grep($Self->{stats}, qr/Optimizations, Clock skip epoch guarded calls\s+[1-9]\d*/);
file_grep_not($Self->{stats}, qr/Optimizations, Clock skip epoch unsupported model/);
my @files = glob_all("$Self->{obj_dir}/$Self->{vm_prefix}___024root__DepSet_*.cpp");
file_grep_any(\@files, qr/__Vclkskip_ep_/);

execute(
    check_finished => 1,
    );

ok(1);
1;
