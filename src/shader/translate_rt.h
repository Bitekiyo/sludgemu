// Ray tracing programs: the traversal loops of console ray queries (see translate_rt.cpp).

#pragma once

#include "common/types.h"

struct Program;
struct Text;
struct Translator;

#define RT_MAX_LOOPS 1024

struct RtLoop {
    u32 header; // block
    u32 parent; // smallest enclosing loop, ~0u for none
    u32 blocks; // blocks in the body
    u64* body;  // bit per block
};

// The program's control flow: blocks in reverse postorder, predecessors, immediate dominators and
// natural loops.
struct RtFlow {
    u32* order;
    u32 order_count;
    u32* rpo_index;  // per block, ~0u where unreached
    u32* idom;       // per block, ~0u where unreached
    u32* pred_first; // per block and one more: where its predecessors start in `preds`
    u32* preds;
    RtLoop loops[RT_MAX_LOOPS];
    u32 loop_count;
    u32 body_words;
};

bool rt_flow_build(const Program& p, RtFlow& f);
void rt_flow_release(RtFlow& f);
bool rt_dominates(const RtFlow& f, u32 a, u32 b);
bool rt_loop_holds(const RtFlow& f, u32 loop, u32 block);

// Registers as one bit set: SGPRs (words 0-1, with VCC, M0 and EXEC at their encodings), VGPRs (words
// 2-5, from REG_VGPR(0)) and SCC (word 6, bit 0).
struct RegSet {
    u64 w[7];
};

#define REG_VGPR(r) (128u + (r))
#define REG_SCC     384u

enum RtVariant : u8 {
    RT_VARIANT_HT,          // a scalar TLAS walk around a per-lane BLAS loop (bvh32)
    RT_VARIANT_SHORT_STACK, // one loop for both levels (bvh64)
};

#define RT_MAX_QUERIES 64
#define RT_MAX_OUTPUTS 48

// What the lifting writes into a live-out where the query hit (it keeps its value where it missed).
enum RtOutputKind : u8 {
    RT_OUT_KEEP,     // nothing: state the desktop query has no counterpart of (the iteration count, stack)
    RT_OUT_T,        // the committed hit distance
    RT_OUT_LEAF,     // the committed triangle's node pointer (to a stand-in: see SHADER_RT_NODE_BYTES)
    RT_OUT_INSTANCE, // the committed instance's node pointer (likewise)
    RT_OUT_BARY_I,   // the committed barycentrics
    RT_OUT_BARY_J,
    RT_OUT_HIT_KIND, // 0xFE for a front face, else 0xFF
};

struct RtOutput {
    u16 reg;   // RegSet numbering
    u32 roles; // what it may hold where the region ends (translate_rt.cpp RtRole bits)
    RtOutputKind kind;
};

// One traversal region: the loop of a console ray query's Proceed.
struct RtQuery {
    u32 loop;   // RtFlow loop, ~0u if none
    u32 header; // its header block
    u32 exit;   // the block all its exits lead to (through blocks that only jump), ~0u if none
    RtVariant variant;
    u32 ix[2]; // the intersections
    u32 ix_count;
    u32 node_reg[2]; // per intersection: the register holding its node pointer, and where it is read
    u32 node_at[2];
    RegSet inputs; // registers whose values from before the region it reads
    // The ray and structure: registers holding them where the region starts (RegSet numbering). `tlas`
    // holds the top-level structure's address >> 8.
    u16 origin[3];
    u16 direction[3];
    u16 tmax;
    u16 tlas;
    u16 tmin_reg; // 0xFFFF: t min is the constant tmin_value (float bits)
    u32 tmin_value;
    u16 mask_reg; // the instance inclusion mask (low byte): 0xFFFF: the constant mask_value
    u8 mask_value;
    RtOutput outputs[RT_MAX_OUTPUTS];
    u32 output_count;
    // Regions with code of the title's inside the walk (any-hit code: what the query's Proceed loop does
    // with a candidate, inlined into the traversal) run that code: the desktop query reports every
    // triangle as a candidate, and the region's own blocks take it as the console traversal reaches it,
    // its instance node first, then its triangle node (see translate_ir_rt.cpp). `feed`: whether this one
    // does. The intersection's block (where each fed node starts), the registers the intersection's
    // address is made of there: the node pointer, the structure base it is added to (shifted left by 5),
    // the committed distance (its t max) and the ray dwords (origin, direction, inverse direction), and its
    // first result register.
    bool feed;
    u32 title_accesses; // title memory reads inside the walk: any-hit code
    u32 feed_block;
    u16 feed_node;
    u16 feed_base;
    u16 feed_tmax;
    u16 feed_ray[9];
    u16 feed_result;
    char failure[128]; // why the region can't be lifted, empty if it can
};

struct RtAnalysis {
    RtFlow flow;
    RtQuery queries[RT_MAX_QUERIES];
    u32 query_count;
    u16* block_query; // per block: 1 + the query whose region holds it, 0 for none
    RegSet* live;     // per block: live registers where it starts, regions as single nodes
    // Scratch: registers per instruction, the role memo and search marks.
    RegSet* reads;
    RegSet* writes;
    u32* memo;
    u8* memo_state;
    u8* visited;
};

// Finds the traversal regions of a ray tracing program and what goes in and out of them. False if out of
// memory; regions that can't be lifted say why in RtQuery::failure.
bool rt_analyze(const Translator& t, RtAnalysis& a);
void rt_release(RtAnalysis& a);

// Development report (shader_tool rt-report).
void rt_report(const Translator& t, Text& out);
