// Yosys internal primitives left in a synth_ice40 netlist (the o_miso tristate).
module \$_TBUF_ (input A, input E, output Y);
  assign Y = E ? A : 1'bz;
endmodule
