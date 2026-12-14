// DESCRIPTION: Verilator: Test ownership-closed NBA epoch skipping (-fclock-skip-epoch)
// Copyright 2026 Etienne Cimon
// SPDX-License-Identifier: CC0-1.0

module sync_sram_bank (
    input  logic        clk_i,
    input  logic        rst_ni,
    input  logic        req_i,
    input  logic        we_i,
    input  logic [5:0]  addr_i,
    input  logic [31:0] wdata_i,
    output logic [31:0] rdata_o
);
    /* verilator no_inline_module */
    logic [31:0] mem [64];
    logic [5:0]  r_addr_q;
    logic [31:0] rdata_q;

    always_ff @(posedge clk_i or negedge rst_ni) begin
        if (!rst_ni) begin
            r_addr_q <= 6'd0;
            rdata_q  <= 32'd0;
        end else begin
            if (req_i && !we_i) r_addr_q <= addr_i;
            if (req_i && we_i)  mem[addr_i] <= wdata_i;
            rdata_q <= (req_i && !we_i) ? mem[addr_i] : mem[r_addr_q];
        end
    end

    assign rdata_o = rdata_q;
endmodule

module pipe_hold_lane (
    input  logic        clk_i,
    input  logic        rst_ni,
    input  logic        in_valid_i,
    input  logic [31:0] op_a_i,
    input  logic [31:0] op_b_i,
    input  logic [1:0]  mode_i,
    output logic        out_valid_o,
    output logic [31:0] result_o
);
    /* verilator no_inline_module */
    logic [1:0]       inp_pipe_valid_q;
    logic [1:0][1:0]  inp_pipe_mode_q;
    logic [63:0]      inp_pipe_operands_q;

    assign inp_pipe_valid_q[1] = in_valid_i;
    assign inp_pipe_mode_q[1]  = mode_i;

    always_ff @(posedge clk_i or negedge rst_ni) begin
        if (!rst_ni) begin
            inp_pipe_valid_q[0] <= 1'b0;
            inp_pipe_mode_q[0]  <= 2'd0;
            inp_pipe_operands_q <= 64'd0;
        end else begin
            inp_pipe_valid_q[0] <= inp_pipe_valid_q[1];
            if (inp_pipe_valid_q[1]) begin
                inp_pipe_mode_q[0]  <= inp_pipe_mode_q[1];
                inp_pipe_operands_q <= {op_b_i, op_a_i};
            end
        end
    end

    logic [31:0] s_sum, s_xor, s_mix;
    always_comb begin
        if (inp_pipe_mode_q[0] == 2'd3) $stop;
        s_sum = inp_pipe_operands_q[31:0] + inp_pipe_operands_q[63:32];
        s_xor = inp_pipe_operands_q[31:0] ^ {inp_pipe_operands_q[47:32], inp_pipe_operands_q[63:48]};
        s_mix = (inp_pipe_mode_q[0] == 2'd0) ? (s_sum ^ 32'h9e3779b9) :
                (inp_pipe_mode_q[0] == 2'd1) ? ((s_sum * 32'd17) + s_xor) :
                                               ((s_xor << 3) | (s_sum >> 29));
        result_o    = s_mix;
        out_valid_o = inp_pipe_valid_q[0];
    end
endmodule

module ext_comb_leaf (
    input  logic [31:0] in_i,
    output logic [31:0] out_o
);
    /* verilator no_inline_module */
    always_comb begin
        out_o = {in_i[15:0], in_i[31:16]} ^ (in_i * 32'h045d9f3b);
    end
endmodule

module ext_cascade_unit (
    input  logic [31:0] x_i,
    input  logic [31:0] y_i,
    output logic [31:0] z_o
);
    /* verilator no_inline_module */
    logic [31:0] mid;
    // Long pure-comb cone: Verilator schedules it into the scope's NBA-region
    // sequent func, which is exactly the ExtKeyedCascade (Family B2) target.
    // 36 statements clears the >=32-statement B2 threshold.
    always_comb begin
        mid = x_i + 32'h9e3779b9;
        mid = mid ^ (y_i << 3);
        mid = mid ^ (y_i >> 29);
        mid = mid * 32'h045d9f3b;
        mid = {mid[15:0], mid[31:16]} ^ mid;
        mid = mid + (x_i >>> 5);
        mid = mid ^ (y_i * 32'h27d4eb2f);
        mid = {mid[7:0], mid[31:8]};
        mid = mid - (x_i ^ 32'h165667b1);
        mid = mid ^ (mid << 13);
        mid = mid ^ (mid >> 17);
        mid = mid ^ (mid << 5);
        mid = mid + y_i;
        mid = mid ^ (x_i << 11);
        mid = mid ^ (x_i >> 7);
        mid = mid * 32'h85ebca6b;
        mid = mid + (y_i >>> 3);
        mid = mid ^ 32'hc2b2ae35;
        mid = {mid[23:0], mid[31:24]};
        mid = mid ^ (y_i << 9);
        mid = mid + (x_i * 32'h27d4eb2d);
        mid = mid ^ (mid >>> 15);
        mid = mid + 32'h165667b1;
        mid = mid ^ (x_i >> 19);
        mid = mid * 32'h9e3779b1;
        mid = mid ^ (y_i >>> 21);
        mid = {mid[15:0], mid[31:16]} + mid;
        mid = mid ^ (x_i << 1);
        mid = mid + (y_i >> 27);
        mid = mid ^ 32'h85ebca77;
        mid = mid * 32'hc2b2ae3d;
        mid = mid ^ (x_i >>> 17);
        mid = mid + (y_i << 25);
        mid = mid ^ (mid >> 3);
        mid = mid + 32'h27d4eb2f;
        mid = mid ^ (x_i << 7);
    end
    ext_comb_leaf u_leaf (.in_i(mid), .out_o(z_o));
endmodule

module public_rw_hazard (
    input  logic        clk_i,
    input  logic        rst_ni,
    input  logic        en_i,
    input  logic [31:0] d_i,
    output logic [31:0] q_o
);
    /* verilator no_inline_module */
    logic [31:0] pub_q /* verilator public_flat_rw */;
    always_ff @(posedge clk_i or negedge rst_ni) begin
        if (!rst_ni) pub_q <= 32'd0;
        else if (en_i) pub_q <= d_i;
    end
    assign q_o = pub_q ^ 32'h55aa55aa;
endmodule

module free_running_counter (
    input  logic        clk_i,
    input  logic        rst_ni,
    input  logic        gate_i,
    output logic [31:0] cnt_o
);
    /* verilator no_inline_module */
    always_ff @(posedge clk_i or negedge rst_ni) begin
        if (!rst_ni) cnt_o <= 32'd0;
        else         cnt_o <= cnt_o + 32'd1 + {31'd0, gate_i};
    end
endmodule

module t (/*AUTOARG*/
    // Inputs
    clk
);
    input clk;
    int unsigned cyc = 0;
    logic rst_n = 1'b0;

    logic [1:0]  s_req = 2'b00;
    logic [1:0]  s_we  = 2'b00;
    logic [5:0]  s_addr = 6'd0;
    logic [31:0] s_wdata = 32'd0;
    logic [1:0][31:0] s_rdata;

    logic [1:0]  p_vld = 2'b00;
    logic [31:0] p_a = 32'd0, p_b = 32'd0;
    logic [1:0]  p_mode = 2'd0;
    logic [1:0]        p_ovld;
    logic [1:0][31:0]  p_res;
    logic [1:0][31:0]  ext_z;
    logic [31:0]       pub_val;
    logic [31:0]       cnt_val;

    for (genvar g = 0; g < 2; g++) begin : gen_banks
        sync_sram_bank u_sram (
            .clk_i(clk), .rst_ni(rst_n),
            .req_i(s_req[g]), .we_i(s_we[g]),
            .addr_i(s_addr), .wdata_i(s_wdata ^ (32'(g) << 16)),
            .rdata_o(s_rdata[g])
        );
        pipe_hold_lane u_pipe (
            .clk_i(clk), .rst_ni(rst_n),
            .in_valid_i(p_vld[g]),
            .op_a_i(p_a + 32'(g)), .op_b_i(p_b ^ (32'(g) << 8)),
            .mode_i(p_mode),
            .out_valid_o(p_ovld[g]), .result_o(p_res[g])
        );
        ext_cascade_unit u_ext (
            .x_i(ref_pa[g]), .y_i(ref_pb[g]), .z_o(ext_z[g])
        );
    end

    public_rw_hazard u_pub (
        .clk_i(clk), .rst_ni(rst_n), .en_i(p_vld[0]), .d_i(p_a), .q_o(pub_val)
    );

    free_running_counter u_cnt (
        .clk_i(clk), .rst_ni(rst_n), .gate_i(s_req[0]), .cnt_o(cnt_val)
    );

    // Reference models
    logic [31:0] ref_mem [2][64];
    logic [5:0]  ref_raddr [2];
    logic [31:0] ref_rdata [2];
    logic [1:0]  ref_pvld;
    logic [1:0]  ref_pmode [2];
    logic [1:0][31:0] ref_pa, ref_pb;
    logic [31:0] ref_cnt = 32'd0;

    function automatic logic [31:0] calc_pipe(input logic [31:0] a, input logic [31:0] b, input logic [1:0] m);
        logic [31:0] sm, xr;
        sm = a + b;
        xr = a ^ {b[15:0], b[31:16]};
        return (m == 2'd0) ? (sm ^ 32'h9e3779b9) :
               (m == 2'd1) ? ((sm * 32'd17) + xr) :
                             ((xr << 3) | (sm >> 29));
    endfunction

    // Mirrors ext_cascade_unit's comb cone + ext_comb_leaf exactly.
    function automatic logic [31:0] calc_ext(input logic [31:0] a, input logic [31:0] b);
        logic [31:0] m;
        m = a + 32'h9e3779b9;
        m = m ^ (b << 3);
        m = m ^ (b >> 29);
        m = m * 32'h045d9f3b;
        m = {m[15:0], m[31:16]} ^ m;
        m = m + (a >>> 5);
        m = m ^ (b * 32'h27d4eb2f);
        m = {m[7:0], m[31:8]};
        m = m - (a ^ 32'h165667b1);
        m = m ^ (m << 13);
        m = m ^ (m >> 17);
        m = m ^ (m << 5);
        m = m + b;
        m = m ^ (a << 11);
        m = m ^ (a >> 7);
        m = m * 32'h85ebca6b;
        m = m + (b >>> 3);
        m = m ^ 32'hc2b2ae35;
        m = {m[23:0], m[31:24]};
        m = m ^ (b << 9);
        m = m + (a * 32'h27d4eb2d);
        m = m ^ (m >>> 15);
        m = m + 32'h165667b1;
        m = m ^ (a >> 19);
        m = m * 32'h9e3779b1;
        m = m ^ (b >>> 21);
        m = {m[15:0], m[31:16]} + m;
        m = m ^ (a << 1);
        m = m + (b >> 27);
        m = m ^ 32'h85ebca77;
        m = m * 32'hc2b2ae3d;
        m = m ^ (a >>> 17);
        m = m + (b << 25);
        m = m ^ (m >> 3);
        m = m + 32'h27d4eb2f;
        m = m ^ (a << 7);
        return {m[15:0], m[31:16]} ^ (m * 32'h045d9f3b);
    endfunction

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            s_req   <= 2'b00;
            s_we    <= 2'b00;
            p_vld   <= 2'b00;
            s_addr  <= 6'd0;
            s_wdata <= 32'd0;
            p_a     <= 32'd0;
            p_b     <= 32'd0;
            p_mode  <= 2'd0;
        end else begin
            // Drive sparse SRAM and pipeline traffic, including the critical T-write-to-r_addr_q
            // followed by T+1 idle sync check at cyc 40..45!
            s_req   <= 2'b00;
            s_we    <= 2'b00;
            p_vld   <= 2'b00;
            s_addr  <= 6'((cyc * 7) & 63);
            s_wdata <= 32'hCAFE_0000 ^ (cyc * 32'h0101_0103);
            p_a     <= (cyc * 32'h1234_5679) ^ 32'hdead_beef;
            p_b     <= (cyc * 32'h9e37_79b1) + 32'd99;
            p_mode  <= 2'(cyc % 3);

            if (cyc >= 6 && cyc < 22) begin
                s_req  <= 2'b11;
                s_we   <= 2'b11;
                s_addr <= 6'(cyc - 6);
            end else if (cyc == 30) begin
                s_req  <= 2'b11;
                s_we   <= 2'b00;
                s_addr <= 6'd5;
            end else if (cyc == 40) begin
                s_req   <= 2'b01;
                s_we    <= 2'b01;
                s_addr  <= 6'd5;
                s_wdata <= 32'hA5A5_5A5A;
            end else if ((cyc % 37) == 0) begin
                s_req  <= 2'b10;
                s_we   <= cyc[0] ? 2'b10 : 2'b00;
                s_addr <= 6'((cyc / 37) & 15);
            end

            if ((cyc % 29) == 0) p_vld <= 2'b01;
            else if ((cyc % 53) == 0) p_vld <= 2'b11;
        end
    end

    always_ff @(posedge clk) begin
        cyc <= cyc + 1;

        if (cyc < 4 || (cyc >= 600 && cyc < 603)) begin
            rst_n <= 1'b0;
        end else begin
            rst_n <= 1'b1;
        end

        // Reference update & exact cycle-by-cycle checks
        if (!rst_n) begin
            ref_raddr[0] <= 6'd0;
            ref_raddr[1] <= 6'd0;
            ref_rdata[0] <= 32'd0;
            ref_rdata[1] <= 32'd0;
            ref_pvld     <= 2'b00;
            ref_pmode[0] <= 2'd0; ref_pmode[1] <= 2'd0;
            ref_pa[0]    <= 32'd0; ref_pb[0]   <= 32'd0;
            ref_pa[1]    <= 32'd0; ref_pb[1]   <= 32'd0;
            ref_cnt      <= 32'd0;
        end else begin
            if (cnt_val !== ref_cnt) begin
                $display("FAIL counter cyc=%0d got=%h exp=%h", cyc, cnt_val, ref_cnt);
                $stop;
            end
            for (int g = 0; g < 2; g++) begin
                if (cyc >= 26) begin
                    if (s_rdata[g] !== ref_rdata[g]) begin
                        $display("FAIL sram[%0d] cyc=%0d got=%h exp=%h", g, cyc, s_rdata[g], ref_rdata[g]);
                        $stop;
                    end
                end
                if (p_ovld[g] !== ref_pvld[g]) begin
                    $display("FAIL pipe ovld[%0d] cyc=%0d got=%b exp=%b", g, cyc, p_ovld[g], ref_pvld[g]);
                    $stop;
                end
                if (p_res[g] !== calc_pipe(ref_pa[g], ref_pb[g], ref_pmode[g])) begin
                    $display("FAIL pipe res[%0d] cyc=%0d got=%h exp=%h", g, cyc, p_res[g],
                             calc_pipe(ref_pa[g], ref_pb[g], ref_pmode[g]));
                    $stop;
                end
                if (ext_z[g] !== calc_ext(ref_pa[g], ref_pb[g])) begin
                    $display("FAIL ext_z[%0d] cyc=%0d got=%h exp=%h", g, cyc, ext_z[g],
                             calc_ext(ref_pa[g], ref_pb[g]));
                    $stop;
                end
                if (g == 0 && (pub_val !== (ref_pa[0] ^ 32'h55aa55aa))) begin
                    $display("FAIL pub_val cyc=%0d got=%h exp=%h", cyc, pub_val, ref_pa[0] ^ 32'h55aa55aa);
                    $stop;
                end
                if (s_req[g] && !s_we[g]) ref_raddr[g] <= s_addr;
                if (s_req[g] && s_we[g])  ref_mem[g][s_addr] <= (s_wdata ^ (32'(g) << 16));
                ref_rdata[g] <= (s_req[g] && !s_we[g]) ? ref_mem[g][s_addr] : ref_mem[g][ref_raddr[g]];
                ref_pvld[g] <= p_vld[g];
                if (p_vld[g]) begin
                    ref_pmode[g] <= p_mode;
                    ref_pa[g]    <= p_a + 32'(g);
                    ref_pb[g]    <= p_b ^ (32'(g) << 8);
                end
            end
            ref_cnt <= ref_cnt + 32'd1 + {31'd0, s_req[0]};
        end

        if (cyc == 1200) begin
            $write("*-* All Finished *-*\n");
            $finish;
        end
    end
endmodule
