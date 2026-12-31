// Copyright 2026 Etienne Cimon
// SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0

module t;
   logic [63:0] lanes [2] = '{default:'0};
   logic clk = 0;
   logic sampled;
   wire match = lanes[1][7:4] == 4'ha && lanes[0][3:0] == 4'h5;
   always_ff @(posedge clk) sampled <= match;
   initial begin
      #1;
      lanes[1] = 64'ha0;
      lanes[0] = 64'h5;
      #1;
      clk = 1;
      #1;
      if (!sampled || !match) $stop;
      clk = 0;
      lanes[0][2] = 1'b0;
      #1;
      clk = 1;
      #1;
      if (sampled || match) $stop;
      $write("*-* All Finished *-*\n");
      $finish;
   end
endmodule
