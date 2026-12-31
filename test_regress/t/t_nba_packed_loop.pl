#!/usr/bin/env perl
if (!$::Driver) { use FindBin; exec("$FindBin::Bin/bootstrap.pl", @ARGV, $0); die; }
# DESCRIPTION: Verilator: Packed NBA selects in a rolled loop
# Copyright 2026 Etienne Cimon
# SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0

scenarios(vlt => 1);
compile(verilator_flags2 => ["--unroll-count 1 --unroll-stmts 1"]);
execute(check_finished => 1);
ok(1);
1;
