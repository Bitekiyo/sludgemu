#include "shader/dxil/dxil_bitstream.h"

void DxilBitWriter::release() {
    out.release();
    abbrevs_.release();
    info_abbrevs_.release();
    pending_ = 0;
    pending_bits_ = 0;
    width_ = 2;
    depth_ = 0;
    info_target_ = 0xFFFFFFFFu;
    error_ = nullptr;
}

void DxilBitWriter::put_word(u32 w) {
    out.put_u32(w);
}

void DxilBitWriter::fixed(u64 value, u32 width) {
    if (width > 32) { // the accumulator holds at most 63 bits: split wide fields
        fixed(value & 0xFFFFFFFFu, 32);
        fixed(value >> 32, width - 32);
        return;
    }
    if (width == 0)
        return;
    if (width < 64 && (value >> width) != 0)
        fail("value does not fit its fixed field");
    pending_ |= (value & ((1ull << width) - 1)) << pending_bits_;
    pending_bits_ += width;
    if (pending_bits_ >= 32) {
        put_word((u32)pending_);
        pending_ >>= 32;
        pending_bits_ -= 32;
    }
}

void DxilBitWriter::vbr(u64 value, u32 width) {
    if (width < 2 || width > 32) {
        fail("bad VBR width");
        return;
    }
    u64 limit = 1ull << (width - 1);
    while (value >= limit) {
        fixed((value & (limit - 1)) | limit, width);
        value >>= width - 1;
    }
    fixed(value, width);
}

void DxilBitWriter::char6(char c) {
    u32 v;
    if (c >= 'a' && c <= 'z')
        v = (u32)(c - 'a');
    else if (c >= 'A' && c <= 'Z')
        v = (u32)(c - 'A') + 26;
    else if (c >= '0' && c <= '9')
        v = (u32)(c - '0') + 52;
    else if (c == '.')
        v = 62;
    else if (c == '_')
        v = 63;
    else {
        fail("character not encodable as char6");
        v = 0;
    }
    fixed(v, 6);
}

void DxilBitWriter::align32() {
    if (pending_bits_ > 0) {
        put_word((u32)pending_);
        pending_ = 0;
        pending_bits_ = 0;
    }
}

void DxilBitWriter::magic(u8 a, u8 b, u8 c, u8 d) {
    fixed(a, 8);
    fixed(b, 8);
    fixed(c, 8);
    fixed(d, 8);
}

void DxilBitWriter::enter_block(u32 block_id, u32 abbrev_width) {
    if (depth_ == ARRAY_COUNT(blocks_)) {
        fail("blocks nested too deeply");
        return;
    }
    fixed(DXIL_ENTER_SUBBLOCK, width_);
    vbr(block_id, 8);
    vbr(abbrev_width, 4);
    align32();
    OpenBlock& b = blocks_[depth_++];
    b.length_word = out.size / 4;
    b.outer_width = width_;
    b.abbrev_base = abbrevs_.count;
    b.block_id = block_id;
    put_word(0); // the length, patched by end_block
    width_ = abbrev_width;
    // Abbreviations BLOCKINFO defined for this block id come first.
    for (u32 i = 0; i < info_abbrevs_.count; i++)
        if (info_abbrevs_[i].block_id == block_id)
            abbrevs_.push(info_abbrevs_[i].abbrev);
    if (block_id == DXIL_BLOCKINFO_BLOCK_ID)
        info_target_ = 0xFFFFFFFFu;
}

void DxilBitWriter::end_block() {
    if (depth_ == 0) {
        fail("end_block without a block");
        return;
    }
    fixed(DXIL_END_BLOCK, width_);
    align32();
    OpenBlock& b = blocks_[--depth_];
    if (!out.failed) {
        u32 words = out.size / 4 - b.length_word - 1;
        memcpy(out.data + (usize)b.length_word * 4, &words, 4);
    }
    width_ = b.outer_width;
    abbrevs_.count = b.abbrev_base;
}

void DxilBitWriter::blockinfo_target(u32 block_id) {
    if (depth_ == 0 || blocks_[depth_ - 1].block_id != DXIL_BLOCKINFO_BLOCK_ID) {
        fail("blockinfo_target outside the BLOCKINFO block");
        return;
    }
    u64 op = block_id;
    record(1, &op, 1); // SETBID
    info_target_ = block_id;
}

u32 DxilBitWriter::define_abbrev(const DxilAbbrev& abbrev) {
    if (abbrev.count == 0 || abbrev.count > DXIL_ABBREV_MAX_OPS) {
        fail("bad abbreviation");
        return 0;
    }
    fixed(DXIL_DEFINE_ABBREV, width_);
    vbr(abbrev.count, 5);
    for (u32 i = 0; i < abbrev.count; i++) {
        const DxilAbbrevOp& op = abbrev.ops[i];
        bool literal = op.encoding == DXIL_ABBREV_LITERAL;
        fixed(literal ? 1 : 0, 1);
        if (literal) {
            vbr(op.value, 8);
            continue;
        }
        fixed(op.encoding, 3);
        if (op.encoding == DXIL_ABBREV_FIXED || op.encoding == DXIL_ABBREV_VBR)
            vbr(op.value, 5);
    }
    bool in_blockinfo = depth_ > 0 && blocks_[depth_ - 1].block_id == DXIL_BLOCKINFO_BLOCK_ID;
    if (in_blockinfo) {
        if (info_target_ == 0xFFFFFFFFu) {
            fail("abbreviation in BLOCKINFO before SETBID");
            return 0;
        }
        InfoAbbrev* e = info_abbrevs_.push();
        if (!e)
            return 0;
        e->block_id = info_target_;
        e->abbrev = abbrev;
        u32 n = 0;
        for (u32 i = 0; i < info_abbrevs_.count; i++)
            n += info_abbrevs_[i].block_id == info_target_;
        return DXIL_FIRST_APPLICATION_ABBREV + n - 1;
    }
    abbrevs_.push(abbrev);
    u32 base = depth_ > 0 ? blocks_[depth_ - 1].abbrev_base : 0;
    return DXIL_FIRST_APPLICATION_ABBREV + (abbrevs_.count - base) - 1;
}

void DxilBitWriter::record(u32 code, const u64* ops, u32 count) {
    fixed(DXIL_UNABBREV_RECORD, width_);
    vbr(code, 6);
    vbr(count, 6);
    for (u32 i = 0; i < count; i++)
        vbr(ops[i], 6);
}

void DxilBitWriter::emit_op(const DxilAbbrevOp& op, u64 value) {
    switch (op.encoding) {
    case DXIL_ABBREV_FIXED:
        fixed(value, (u32)op.value);
        break;
    case DXIL_ABBREV_VBR:
        vbr(value, (u32)op.value);
        break;
    case DXIL_ABBREV_CHAR6:
        char6((char)value);
        break;
    default:
        fail("abbreviation op cannot encode a scalar");
        break;
    }
}

void DxilBitWriter::record_abbrev(u32 abbrev_id, const u64* values, u32 count, const u8* blob,
                                  u32 blob_size) {
    u32 base = depth_ > 0 ? blocks_[depth_ - 1].abbrev_base : 0;
    u32 index = abbrev_id - DXIL_FIRST_APPLICATION_ABBREV;
    if (abbrev_id < DXIL_FIRST_APPLICATION_ABBREV || base + index >= abbrevs_.count) {
        fail("unknown abbreviation id");
        return;
    }
    const DxilAbbrev& a = abbrevs_[base + index];
    fixed(abbrev_id, width_);
    u32 v = 0;
    for (u32 i = 0; i < a.count; i++) {
        const DxilAbbrevOp& op = a.ops[i];
        if (op.encoding == DXIL_ABBREV_LITERAL) {
            if (v >= count || values[v] != op.value)
                fail("record does not match its abbreviation's literal");
            v++;
        } else if (op.encoding == DXIL_ABBREV_ARRAY) {
            if (i + 2 != a.count) {
                fail("array must be the second to last abbreviation op");
                return;
            }
            vbr(count - v, 6);
            for (; v < count; v++)
                emit_op(a.ops[i + 1], values[v]);
            return;
        } else if (op.encoding == DXIL_ABBREV_BLOB) {
            vbr(blob_size, 6);
            align32();
            for (u32 b = 0; b < blob_size; b++)
                fixed(blob[b], 8);
            align32();
        } else {
            if (v >= count) {
                fail("record has fewer operands than its abbreviation");
                return;
            }
            emit_op(op, values[v++]);
        }
    }
    if (v != count)
        fail("record has more operands than its abbreviation");
}
