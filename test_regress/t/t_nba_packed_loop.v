// DESCRIPTION: Verilator: Concurrent port accepts must all survive NBA commit
// Copyright 2026 Etienne Cimon
// SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0

module t(clk);
   input clk;
   logic [2:0] cycle = 0;
   logic [3:0] pending;
   logic [15:0] data;

   always @(posedge clk) begin
      cycle <= cycle + 1'b1;
      pending[0] <= 1'b0;
      for (int p = 0; p < 4; ++p) begin
         if (cycle == 0 || p[0]) begin
            pending[p] <= !cycle[0];
            data[p*4 +: 4] <= p[3:0] + {1'b0, cycle};
         end
      end
      if (cycle == 1) begin
         if (pending !== 4'hf || data !== 16'h3210) $stop;
      end
      if (cycle == 2) begin
         if (pending !== 4'h4 || data !== 16'h4220) $stop;
         $write("*-* All Finished *-*\n");
         $finish;
      end
   end
endmodule
