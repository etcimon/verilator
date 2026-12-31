#!/usr/bin/env perl
if (!$::Driver) { use FindBin; exec("$FindBin::Bin/bootstrap.pl", @ARGV, $0); die; }
# DESCRIPTION: Verilator: timed writes through array and bit selects
# Copyright 2026 Etienne Cimon
# SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0

scenarios(vlt => 1);
if (!$Self->have_coroutines) {
    skip("No coroutine support");
} else {
    compile(verilator_flags2 => ["--exe --main --timing"], make_main => 0);
    execute(check_finished => 1);
}
ok(1);
1;
