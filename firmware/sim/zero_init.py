#!/usr/bin/env python3
"""Give every register declaration in a yosys write_verilog netlist a zero
initial value (memories excepted), as iCE40 flip-flops are 0 after
configuration. Rewrites the file in place.

    zero_init.py <netlist.v>
"""
import re
import sys

# "  reg [7:0] \\name ;" or "  reg name;" without an initialiser
REG = re.compile(r'^(\s*reg\s+(?:\[[^\]]+\]\s+)?)(\\\S+ |[A-Za-z_][\w$]*)\s*;\s*$')


def main():
    path = sys.argv[1]
    with open(path, encoding='utf-8') as f:
        lines = f.readlines()
    out = []
    for line in lines:
        m = REG.match(line)
        out.append(f'{m.group(1)}{m.group(2).rstrip()} = 0;\n' if m else line)
    with open(path, 'w', encoding='utf-8') as f:
        f.writelines(out)


if __name__ == '__main__':
    main()
