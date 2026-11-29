"""Generates src/shader/dxil_ops.inc, the dx.op table, from DirectXShaderCompiler's public sources.

Usage: python gen_dxil_ops.py <DxilConstants.h> <DxilOperations.cpp> <out dxil_ops.inc>

Inputs are DXC's include/dxc/DXIL/DxilConstants.h (opcode numbers) and lib/DXIL/DxilOperations.cpp (the
generated OPCODE-OLOADS property table and OPCODE-OLOAD-FUNCS signature switch), both under the University
of Illinois/NCSA Open Source License (see THIRD_PARTY.md). The files are read as text; nothing from them
is executed. Ops whose signatures use types the IR does not model (user-defined structs of ray tracing,
work-graph node handles, pointers of the min-precision register helpers) are left out and listed in the
output's header.
"""

import re
import sys

# DxilOperations.cpp argument type -> signature character (legend repeated in the output).
TYPE_CHARS = {
    "pV": "v", "pETy": "o", "pI1": "b", "pI8": "c", "pI16": "w", "pI32": "i", "pI64": "l",
    "pF16": "h", "pF32": "f", "pF64": "d", "pRes": "H", "RRT(pETy)": "R", "CBRT(pETy)": "C",
    "pDim": "D", "pPos": "P", "pSDT": "S", "p4I32": "4", "resBind": "B", "resProperty": "Q",
    "pI32C": "Y", "p2I32": "T", "VEC4(pETy)": "V",
}

OVERLOAD_NAMES = ["VOID", "F16", "F32", "F64", "I1", "I8", "I16", "I32", "I64", "UDT", "OBJ"]

# DXC's license notice, which redistributions of derived source must keep (reproduced in the output).
NCSA_NOTICE = """University of Illinois/NCSA Open Source License

Copyright (c) 2003-2015 University of Illinois at Urbana-Champaign.
All rights reserved.

Developed by: LLVM Team, University of Illinois at Urbana-Champaign, http://llvm.org
(DirectXShaderCompiler: Microsoft Corporation, under the same license)

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal with
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

    * Redistributions of source code must retain the above copyright notice,
      this list of conditions and the following disclaimers.

    * Redistributions in binary form must reproduce the above copyright notice,
      this list of conditions and the following disclaimers in the
      documentation and/or other materials provided with the distribution.

    * Neither the names of the LLVM Team, University of Illinois at
      Urbana-Champaign, nor the names of its contributors may be used to
      endorse or promote products derived from this Software without specific
      prior written permission.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
CONTRIBUTORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS WITH THE
SOFTWARE."""

ATTRS = {
    "ReadNone": "DXIL_ATTR_READNONE",
    "ReadOnly": "DXIL_ATTR_READONLY",
    "None": "DXIL_ATTR_NONE",
    "NoDuplicate": "DXIL_ATTR_NODUPLICATE",
    "NoReturn": "DXIL_ATTR_NORETURN",
}


def section(text, name):
    begin = text.index("// %s:BEGIN" % name)
    end = text.index("// %s:END" % name, begin)
    return text[begin:end]


def read_opcodes(constants):
    body = constants[constants.index("enum class OpCode"):]
    body = body[:body.index("NumOpCodes")]
    codes = {}
    for name, value in re.findall(r"^\s*(\w+)\s*=\s*(\d+)\s*,", body, re.M):
        codes[name] = int(value)
    return codes


def read_properties(ops_cpp):
    props = []
    pattern = re.compile(
        r"\{\s*OC::(\w+),\s*\"(\w+)\",\s*OCC::(\w+),\s*\"(\w+)\",\s*\{([^}]*)\},\s*Attribute::(\w+),\s*\}",
        re.S)
    for m in pattern.finditer(section(ops_cpp, "OPCODE-OLOADS")):
        oc, name, _, op_class, bools, attr = m.groups()
        flags = [b.strip() == "true" for b in bools.split(",")]
        if len(flags) != len(OVERLOAD_NAMES):
            raise SystemExit("unexpected overload list for %s" % oc)
        props.append((oc, name, op_class, flags, attr))
    return props


def read_signatures(ops_cpp):
    sigs = {}
    pending = []
    current = None
    for line in section(ops_cpp, "OPCODE-OLOAD-FUNCS").splitlines():
        line = line.split("//")[0].strip()
        if not line:
            continue
        m = re.match(r"case OpCode::(\w+):", line)
        if m:
            if current is not None:
                pending = []
                current = None
            pending.append(m.group(1))
            continue
        if line == "break;":
            for name in pending:
                sigs[name] = current or []
            pending = []
            current = None
            continue
        m = re.match(r"(A\((\w+)\)|RRT\(pETy\)|CBRT\(pETy\)|VEC4\(pETy\));", line)
        if not m:
            raise SystemExit("unexpected line in signature switch: %r" % line)
        token = m.group(2) if m.group(2) else m.group(1)
        if current is None:
            current = []
        current.append(token)
    return sigs


def main():
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    constants = open(sys.argv[1], encoding="utf-8").read()
    ops_cpp = open(sys.argv[2], encoding="utf-8").read()
    codes = read_opcodes(constants)
    props = read_properties(ops_cpp)
    sigs = read_signatures(ops_cpp)

    rows = []
    skipped = []
    for oc, name, op_class, flags, attr in props:
        if op_class == "reserved" or oc.startswith("Reserved"):
            continue
        sig = sigs.get(oc)
        if sig is None:
            raise SystemExit("no signature for %s" % oc)
        if len(sig) < 2 or sig[1] != "pI32":
            raise SystemExit("%s: second parameter is not the opcode" % oc)
        types = [sig[0]] + sig[2:]
        if any(t not in TYPE_CHARS for t in types):
            skipped.append((codes[oc], name, [t for t in types if t not in TYPE_CHARS]))
            continue
        overloads = [OVERLOAD_NAMES[i] for i, f in enumerate(flags) if f]
        if "UDT" in overloads or "OBJ" in overloads:
            skipped.append((codes[oc], name, ["udt/obj overload"]))
            continue
        mask = " | ".join("DXIL_OL_" + o for o in overloads) if overloads else "0"
        sig_text = "".join(TYPE_CHARS[t] for t in types)
        rows.append((codes[oc], name, op_class, mask, ATTRS[attr], sig_text))

    rows.sort()
    out = []
    out.append("// GENERATED by tools/gen_dxil_ops.py from DirectXShaderCompiler v1.8.2502")
    out.append("// (include/dxc/DXIL/DxilConstants.h, lib/DXIL/DxilOperations.cpp; University of Illinois/NCSA")
    out.append("// Open Source License, see THIRD_PARTY.md). Do not edit; regenerate instead.")
    out.append("//")
    for line in NCSA_NOTICE.splitlines():
        out.append(("// " + line).rstrip())
    out.append("//")
    out.append("// DXIL_OP(name, opcode, op_class, overloads, attribute, signature)")
    out.append("//   name       DXIL's own op name (DXIL.rst spelling, kept so it greps against the spec)")
    out.append("//   op_class   the function is declared as dx.op.<op_class>[.<overload>]")
    out.append("//   overloads  DXIL_OL_* bits of the allowed overload types (0: not overloaded)")
    out.append("//   attribute  DXIL_ATTR_* function attribute of the declaration")
    out.append("//   signature  result type, then the parameters after the leading i32 opcode, one character each:")
    out.append("//              v void, o the overload type, b i1, c i8, w i16, i i32, l i64, h half, f float,")
    out.append("//              d double, H %dx.types.Handle, R %dx.types.ResRet.<overload>,")
    out.append("//              C %dx.types.CBufRet.<overload>, D %dx.types.Dimensions, P %dx.types.SamplePos,")
    out.append("//              S %dx.types.splitdouble, 4 %dx.types.fouri32, B %dx.types.ResBind,")
    out.append("//              Q %dx.types.ResourceProperties, Y %dx.types.i32c, T %dx.types.twoi32,")
    out.append("//              V %dx.types.four<overload>")
    out.append("//")
    out.append("// Left out (types the IR does not model):")
    for code, name, why in skipped:
        out.append("//   %3d %s (%s)" % (code, name, ", ".join(why)))
    out.append("")
    for code, name, op_class, mask, attr, sig in rows:
        out.append('DXIL_OP(%s, %d, "%s", %s, %s, "%s")' % (name, code, op_class, mask, attr, sig))
    out.append("")
    with open(sys.argv[3], "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(out))
    print("%d ops written, %d left out" % (len(rows), len(skipped)))


if __name__ == "__main__":
    main()
