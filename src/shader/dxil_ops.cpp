#include "shader/dxil_ops.h"

#include <string.h>

static constexpr DxilOpInfo k_ops[] = {
#define DXIL_OP(name, opcode, op_class, overloads, attr, signature)                                          \
    {#name, op_class, overloads, opcode, attr, signature},
#include "shader/dxil_ops.inc"
#undef DXIL_OP
};

// Opcode -> 1 + index into k_ops (0: no entry), built at compile time.
struct DxilOpIndex {
    u8 slot[DXIL_OPCODE_LIMIT];
};

static constexpr DxilOpIndex make_index() {
    DxilOpIndex index = {};
    for (u32 i = 0; i < ARRAY_COUNT(k_ops); i++)
        index.slot[k_ops[i].opcode] = (u8)(i + 1);
    return index;
}

static_assert(ARRAY_COUNT(k_ops) < 255, "the opcode index stores u8 slots");
static constexpr DxilOpIndex k_index = make_index();

const DxilOpInfo* dxil_op_info(u32 opcode) {
    if (opcode >= DXIL_OPCODE_LIMIT || !k_index.slot[opcode])
        return nullptr;
    return &k_ops[k_index.slot[opcode] - 1];
}

IrType dxil_op_default_overload(const DxilOpInfo* op) {
    u32 bits = op->overloads;
    if (bits && !(bits & (bits - 1))) {
        u32 t = 0;
        while (!(bits & (1u << t)))
            t++;
        return (IrType)t;
    }
    return IR_VOID;
}

bool dxil_op_allows(const DxilOpInfo* op, IrType overload) {
    return overload < 32 && (op->overloads & (1u << overload));
}

u32 dxil_op_param_count(const DxilOpInfo* op) {
    return (u32)strlen(op->signature) - 1;
}

IrType dxil_signature_type(char c, IrType overload) {
    switch (c) {
    case 'v':
        return IR_VOID;
    case 'o':
        return overload;
    case 'b':
        return IR_I1;
    case 'c':
        return IR_I8;
    case 'w':
        return IR_I16;
    case 'i':
        return IR_I32;
    case 'l':
        return IR_I64;
    case 'h':
        return IR_F16;
    case 'f':
        return IR_F32;
    case 'd':
        return IR_F64;
    case 'H':
        return IR_HANDLE;
    case 'D':
        return IR_DIMENSIONS;
    case 'P':
        return IR_SAMPLEPOS;
    case 'S':
        return IR_SPLITDOUBLE;
    case '4':
        return IR_FOURI32;
    case 'B':
        return IR_RESBIND;
    case 'Q':
        return IR_RESPROPS;
    case 'Y':
        return IR_I32C;
    case 'T':
        return IR_TWOI32;
    case 'R':
        switch (overload) {
        case IR_I32:
            return IR_RESRET_I32;
        case IR_F32:
            return IR_RESRET_F32;
        case IR_I16:
            return IR_RESRET_I16;
        case IR_F16:
            return IR_RESRET_F16;
        default:
            return IR_TYPE_COUNT;
        }
    case 'C':
        switch (overload) {
        case IR_I32:
            return IR_CBUFRET_I32;
        case IR_F32:
            return IR_CBUFRET_F32;
        default:
            return IR_TYPE_COUNT;
        }
    case 'V':
        return overload == IR_I32 ? IR_FOURI32 : IR_TYPE_COUNT;
    default:
        return IR_TYPE_COUNT;
    }
}

IrType dxil_op_result_type(const DxilOpInfo* op, IrType overload) {
    return dxil_signature_type(op->signature[0], overload);
}

IrType dxil_op_param_type(const DxilOpInfo* op, u32 param, IrType overload) {
    return dxil_signature_type(op->signature[1 + param], overload);
}

IrOpAttr dxil_op_ir_attr(const DxilOpInfo* op) {
    switch (op->attr) {
    case DXIL_ATTR_READNONE:
        return IR_OP_READNONE;
    case DXIL_ATTR_READONLY:
        return IR_OP_READONLY;
    default:
        return IR_OP_SIDE_EFFECTS;
    }
}

const char* dxil_overload_suffix(IrType overload) {
    switch (overload) {
    case IR_I1:
        return "i1";
    case IR_I8:
        return "i8";
    case IR_I16:
        return "i16";
    case IR_I32:
        return "i32";
    case IR_I64:
        return "i64";
    case IR_F16:
        return "f16";
    case IR_F32:
        return "f32";
    case IR_F64:
        return "f64";
    default:
        return "";
    }
}
