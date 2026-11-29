// LLVM bitstream writer: the container format of LLVM bitcode, which DXIL is.
//
// A bitstream is a sequence of little-endian bits written in 32-bit words. Values are fixed-width
// fields, variable-width (VBR: chunks of n-1 data bits plus a continuation bit) or 6-bit characters.
// Content is organized in nested blocks; each block starts with ENTER_SUBBLOCK (its id, the width of
// the abbreviation ids used inside it and its length in words, patched when the block ends) and ends
// with END_BLOCK. Inside a block, records are written either unabbreviated (code and operands as VBR6)
// or through an abbreviation: a record layout defined earlier with DEFINE_ABBREV, in the block itself
// or for every block of an id through the BLOCKINFO block. Abbreviations only make records smaller;
// a reader accepts unabbreviated records everywhere.
//
// Reference: LLVM's "LLVM Bitcode File Format" document (the 3.7 edition matches DXIL).
//
// Usage:
//     DxilBitWriter w;
//     w.magic('B', 'C', 0xC0, 0xDE);
//     w.enter_block(8, 3);
//     u64 ops[] = {1};
//     w.record(1, ops, 1);
//     w.end_block();
//     ... w.out holds the stream; w.failed() tells whether anything went wrong.

#pragma once

#include "common/types.h"
#include "shader/dxil/dxil_buffer.h"

// The fixed abbreviation ids every block has.
enum DxilBuiltinAbbrev : u32 {
    DXIL_END_BLOCK = 0,
    DXIL_ENTER_SUBBLOCK = 1,
    DXIL_DEFINE_ABBREV = 2,
    DXIL_UNABBREV_RECORD = 3,
    DXIL_FIRST_APPLICATION_ABBREV = 4,
};

#define DXIL_BLOCKINFO_BLOCK_ID 0

enum DxilAbbrevEncoding : u8 {
    DXIL_ABBREV_LITERAL = 0, // not part of the encoding: the operand always has `value`
    DXIL_ABBREV_FIXED = 1,   // `value` bits
    DXIL_ABBREV_VBR = 2,     // VBR with `value`-bit chunks
    DXIL_ABBREV_ARRAY = 3,   // a VBR6 count, then that many elements encoded like the next (last) op
    DXIL_ABBREV_CHAR6 = 4,   // [a-zA-Z0-9._] in 6 bits
    DXIL_ABBREV_BLOB = 5,    // a VBR6 byte count, 32-bit alignment, the bytes, 32-bit alignment
};

struct DxilAbbrevOp {
    DxilAbbrevEncoding encoding;
    u64 value; // the literal, or the bit width of FIXED/VBR (1..32)
};

#define DXIL_ABBREV_MAX_OPS 8

// A record layout. ops[0] usually is a literal: the record code.
struct DxilAbbrev {
    u32 count;
    DxilAbbrevOp ops[DXIL_ABBREV_MAX_OPS];
};

class DxilBitWriter {
public:
    DxilBytes out; // whole words written so far (the pending bits are flushed by end_block / align32)

    void release();
    // An error happened (allocation, unbalanced blocks, a record that does not fit its abbreviation).
    bool failed() const { return error_ != nullptr || out.failed; }
    const char* error() const { return out.failed ? "out of memory" : error_; }

    // Raw fields.
    void fixed(u64 value, u32 width); // width 0..64
    void vbr(u64 value, u32 width);   // width 2..32
    void char6(char c);
    void align32();
    void magic(u8 a, u8 b, u8 c, u8 d);

    // Opens a block whose abbreviation ids are `abbrev_width` bits wide. The abbreviations the
    // BLOCKINFO block defined for `block_id` are in effect inside it.
    void enter_block(u32 block_id, u32 abbrev_width);
    void end_block();

    // Defines an abbreviation in the current block and returns its id. Inside the BLOCKINFO block it
    // is registered for the block chosen with blockinfo_target instead (ids then count from 4 in every
    // block of that id, before the block's own definitions).
    u32 define_abbrev(const DxilAbbrev& abbrev);
    // Inside the BLOCKINFO block: the block id the following definitions are for (SETBID).
    void blockinfo_target(u32 block_id);

    // An unabbreviated record: code, then each operand as VBR6.
    void record(u32 code, const u64* ops, u32 count);
    // A record through abbreviation `abbrev_id`: `values` holds every operand the abbreviation
    // consumes, the code first (literal ops must match). A blob op takes `blob`/`blob_size` instead.
    void record_abbrev(u32 abbrev_id, const u64* values, u32 count, const u8* blob = nullptr,
                       u32 blob_size = 0);

private:
    struct OpenBlock {
        u32 length_word;  // index of the word that receives the block length
        u32 outer_width;  // abbreviation width of the enclosing block
        u32 abbrev_base;  // first index in abbrevs_ that belongs to this block
        u32 block_id;
    };
    struct InfoAbbrev {
        u32 block_id;
        DxilAbbrev abbrev;
    };

    void put_word(u32 w);
    void fail(const char* why) {
        if (!error_)
            error_ = why;
    }
    void emit_op(const DxilAbbrevOp& op, u64 value);

    u64 pending_ = 0;     // bits not yet in a whole word
    u32 pending_bits_ = 0;
    u32 width_ = 2;       // abbreviation id width of the current block (2 at the top level)
    OpenBlock blocks_[8];
    u32 depth_ = 0;
    DxilArray<DxilAbbrev> abbrevs_;     // abbreviations of the open blocks, innermost last
    DxilArray<InfoAbbrev> info_abbrevs_; // BLOCKINFO definitions
    u32 info_target_ = 0xFFFFFFFFu;
    const char* error_ = nullptr;
};
