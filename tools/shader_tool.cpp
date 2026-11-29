// shader_tool: console shader code analysis.
//
//   shader_tool disasm <code.bin>          disassemble raw GPU code
//   shader_tool stats <dir> [name filter]  instruction statistics over the unique programs in a dump
//                                          directory; lists instructions that fail to decode
//   shader_tool translate <dir> <pipeline> <vs|ps>   translate one stage of a dumped pipeline to HLSL
//   shader_tool translate-all <dir> <out dir>        translate every unique program of a dump, write
//                                                    the HLSL and a summary of failures
//   shader_tool retranslate <dir> <out dir> [-v]     the same for a runtime dump (SLUDGE_SHADER_DUMP:
//                                                    <key>.bin code and <key>.info); HLSL goes to
//                                                    <key>_vs/ps/cs/ms.hlsl; -v lists every failure
//   shader_tool pipelines <dir>                      what the graphics packets of a dump say: stages,
//                                                    user SGPRs, clip and cull distances, mesh shapes
//   shader_tool ir-all <dir> [-v] [-o <csv>]         the IR front end over a runtime dump's compute
//                                                    programs: coverage, failures (both front ends'),
//                                                    disagreements with the HLSL front end, ir_verify,
//                                                    timing, instruction and wave operation counts
//                                                    (-o: a CSV row per program)
//   shader_tool ir-dump <dir> <key> [--stub-memory]  one program's IR as text
//   shader_tool dxil-all <dir> [--pso] [--dxc] [-v]  the DXIL backend (IR front end + lowering) over a
//                                                    runtime dump's compute programs: coverage, timing,
//                                                    dxil.dll validation; --pso creates each pipeline
//                                                    with the emulator's root signature, --dxc times
//                                                    the HLSL path on the same programs
//
// Translations are for a desktop device running compute waves of 32 lanes; --wave <min> <max> (before
// the command) names another range of wave sizes.
//
// Dumps hold, per pipeline pNNNNN: _g_packet.bin, _g_meta.bin, _rs.txt (root signature as text) and
// _vs_code.bin / _ps_code.bin. `pipelines` also reads dumps naming pipelines pNNN_mSS (SS: the stages
// with code, a bit per stage in the order PS, VS, GS, ES, HS, LS, FS) with _packet.bin, _meta.bin and
// _stage<i>_code.bin.

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <d3d12.h>
#include <ole2.h> // dxcapi.h needs COM types the lean Windows headers leave out
#include <dxcapi.h>

#include "shader/console_pipeline.h"
#include "shader/dxil/dxil_from_ir.h"
#include "shader/dxil_ops.h"
#include "shader/rdna.h"
#include "shader/translate.h"
#include "shader/translate_ir.h"

static ShaderTarget g_target = {32, 32};

static u8* read_file(const char* path, u32* size) {
    FILE* f = fopen(path, "rb");
    if (!f)
        return nullptr;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8* data = (u8*)malloc((usize)n + 4);
    if (data && fread(data, 1, (usize)n, f) != (usize)n) {
        free(data);
        data = nullptr;
    }
    fclose(f);
    *size = (u32)n;
    return data;
}

static int disasm(const char* path) {
    u32 size = 0;
    u8* data = read_file(path, &size);
    if (!data) {
        fprintf(stderr, "cannot read %s\n", path);
        return 1;
    }
    const u32* code = (const u32*)data;
    u32 dwords = size / 4;
    u32 offset = 0;
    char text[256];
    while (offset / 4 < dwords) {
        RdnaInst in;
        if (!rdna_decode(code, dwords, offset, &in)) {
            printf("  %06X: %08X  <invalid>\n", offset, code[offset / 4]);
            offset += 4;
            continue;
        }
        if (in.op == OP_S_CODE_END)
            break;
        rdna_disassemble(in, text, sizeof(text));
        char words[40] = {};
        int n = 0;
        for (u32 i = 0; i < in.dwords && i < 3; i++)
            n += snprintf(words + n, sizeof(words) - n, "%08X ", code[offset / 4 + i]);
        printf("  %06X: %-27s %s\n", offset, words, text);
        offset += in.dwords * 4u;
    }
    free(data);
    return 0;
}

// --- stats -------------------------------------------------------------------------------------------

static u64 hash_bytes(const u8* p, u32 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static int stats(const char* dir, const char* filter) {
    static u32 counts[OP_COUNT];
    static char first_file[OP_COUNT][64];
    static u64 seen[1 << 16];
    u32 programs = 0, unique = 0, failures = 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*%s*", dir, filter ? filter : "");
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "no files match %s\n", pattern);
        return 1;
    }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
        u32 size = 0;
        u8* data = read_file(path, &size);
        if (!data)
            continue;
        programs++;
        u64 h = hash_bytes(data, size) | 1;
        u32 slot = (u32)h & 0xFFFF;
        bool fresh = true;
        while (seen[slot]) {
            if (seen[slot] == h) {
                fresh = false;
                break;
            }
            slot = (slot + 1) & 0xFFFF;
        }
        if (fresh) {
            seen[slot] = h;
            unique++;
            const u32* code = (const u32*)data;
            u32 dwords = size / 4;
            for (u32 offset = 0; offset / 4 < dwords;) {
                RdnaInst in;
                if (!rdna_decode(code, dwords, offset, &in)) {
                    if (failures++ < 40)
                        printf("decode failure: %s+%X: %08X %08X\n", fd.cFileName, offset, code[offset / 4],
                               offset / 4 + 1 < dwords ? code[offset / 4 + 1] : 0);
                    break;
                }
                if (in.op == OP_S_CODE_END)
                    break;
                if (!counts[in.op]++)
                    snprintf(first_file[in.op], sizeof(first_file[in.op]), "%s+%X", fd.cFileName, offset);
                offset += in.dwords * 4u;
            }
        }
        free(data);
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    printf("%u programs, %u unique, %u decode failures\n", programs, unique, failures);
    // Most used first.
    for (;;) {
        u32 best = 0;
        for (u32 op = 1; op < OP_COUNT; op++)
            if (counts[op] > counts[best])
                best = op;
        if (!counts[best])
            break;
        printf("%8u  %-28s %s\n", counts[best], rdna_op_name((RdnaOp)best), first_file[best]);
        counts[best] = 0;
    }
    return 0;
}

// --- translation -------------------------------------------------------------------------------------

// The root signature dump: "flags F params N ..." then "param i type T vis V [constants N ...] [range
// type count reg space offset]...".
static bool read_root_layout(const char* path, ConsoleRootLayout* layout) {
    memset(layout, 0, sizeof(*layout));
    FILE* f = fopen(path, "r");
    if (!f)
        return false;
    char line[2048];
    unsigned flags = 0, params = 0;
    if (!fgets(line, sizeof(line), f) || sscanf(line, "flags %x params %u", &flags, &params) != 2) {
        fclose(f);
        return false;
    }
    layout->flags = flags;
    layout->parameter_count = (u8)params;
    for (u32 i = 0; i < params && fgets(line, sizeof(line), f); i++) {
        unsigned index = 0, type = 0, vis = 0;
        int used = 0;
        if (sscanf(line, "param %u type %u vis %u%n", &index, &type, &vis, &used) != 3 ||
            index >= SHADER_MAX_ROOT_PARAMETERS)
            break;
        ConsoleRootParameter& p = layout->parameters[index];
        const char* rest = line + used;
        switch (type) {
        case 0: { // table
            p.type = ROOT_TABLE;
            int n = 0;
            unsigned rt, count, reg, space, offset;
            while (sscanf(rest, " range %u %u %u %u %u%n", &rt, &count, &reg, &space, &offset, &n) == 5 &&
                   p.range_count < SHADER_MAX_TABLE_RANGES) {
                if (rt == 3)
                    p.sampler_table = true;
                TableRange& r = p.ranges[p.range_count++];
                r.kind = rt == 0 ? RANGE_SRV : rt == 1 ? RANGE_UAV : RANGE_CBV;
                r.count = count;
                r.offset = offset;
                rest += n;
            }
            break;
        }
        case 1: {
            unsigned n = 0;
            sscanf(rest, " constants %u", &n);
            p.type = ROOT_CONSTANTS;
            p.constants = (u8)n;
            break;
        }
        case 2:
            p.type = ROOT_CBV;
            break;
        case 3:
            p.type = ROOT_SRV;
            break;
        default:
            p.type = ROOT_UAV;
            break;
        }
    }
    fclose(f);
    return true;
}

// ShaderInfo for one stage of a dumped graphics pipeline.
static bool pipeline_info(const char* dir, const char* name, bool pixel, ShaderInfo* info) {
    char path[MAX_PATH];
    u32 packet_size = 0, meta_size = 0;
    snprintf(path, sizeof(path), "%s\\%s_g_packet.bin", dir, name);
    u8* packet = read_file(path, &packet_size);
    snprintf(path, sizeof(path), "%s\\%s_g_meta.bin", dir, name);
    u8* meta = read_file(path, &meta_size);
    ConsoleRootLayout layout;
    snprintf(path, sizeof(path), "%s\\%s_rs.txt", dir, name);
    bool ok = packet && meta && read_root_layout(path, &layout);
    ConsoleGraphicsShaders g = {};
    ok = ok && console_parse_graphics(packet, packet_size, meta, meta_size, &g);
    if (ok) {
        memset(info, 0, sizeof(*info));
        info->stage = pixel ? SHADER_PIXEL : SHADER_VERTEX;
        console_user_data_layout(layout, CONSOLE_FIRST_ROOT_SGPR_GRAPHICS, info);
        info->user_sgprs = pixel ? g.ps_user_sgprs : g.vs_user_sgprs;
        info->vs_out_cntl = pixel ? 0 : g.vs_out_cntl;
        info->ps_input_addr = g.ps_input_ena;
        info->ps_color_format = g.ps_color_format;
        info->element_count = g.element_count;
        memcpy(info->elements, g.elements, sizeof(g.elements));
    }
    free(packet);
    free(meta);
    return ok;
}

static int translate_one(const char* dir, const char* name, const char* stage) {
    bool pixel = strcmp(stage, "ps") == 0;
    ShaderInfo info;
    if (!pipeline_info(dir, name, pixel, &info)) {
        fprintf(stderr, "cannot read pipeline %s\n", name);
        return 1;
    }
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s_%s_code.bin", dir, name, stage);
    u32 size = 0;
    u8* code = read_file(path, &size);
    if (!code) {
        fprintf(stderr, "cannot read %s\n", path);
        return 1;
    }
    TranslatedShader out = {};
    bool ok = shader_translate(code, size, info, g_target, &out);
    if (out.hlsl.data)
        fputs(out.hlsl.data, stdout);
    if (!ok)
        fprintf(stderr, "translation failed: %s\n", out.error);
    out.hlsl.release();
    free(code);
    return ok ? 0 : 1;
}

struct FailureCount {
    char reason[160];
    u32 count;
    char example[64];
};

// A translation error without the instruction offsets in it (" at 0x1234"), so that failures group by
// what they are.
static void failure_reason(const char* error, char* out, usize size) {
    usize n = 0;
    for (const char* p = error; *p && n + 1 < size;) {
        if (!strncmp(p, " at 0x", 6)) {
            p += 6;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))
                p++;
            continue;
        }
        out[n++] = *p++;
    }
    out[n] = 0;
}

static int translate_all(const char* dir, const char* out_dir) {
    static u64 seen[1 << 16];
    static FailureCount failures[512];
    u32 failure_kinds = 0, programs = 0, translated = 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\p*_g_packet.bin", dir);
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return 1;
    CreateDirectoryA(out_dir, nullptr);
    TranslatedShader out = {};
    do {
        char name[16] = {};
        memcpy(name, fd.cFileName, 6);
        for (u32 stage = 0; stage < 2; stage++) {
            const char* stage_name = stage ? "ps" : "vs";
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%s\\%s_%s_code.bin", dir, name, stage_name);
            u32 size = 0;
            u8* code = read_file(path, &size);
            if (!code)
                continue;
            u64 h = (hash_bytes(code, size) ^ (stage ? 0x9e3779b97f4a7c15ull : 0)) | 1;
            u32 slot = (u32)h & 0xFFFF;
            bool fresh = true;
            while (seen[slot]) {
                if (seen[slot] == h) {
                    fresh = false;
                    break;
                }
                slot = (slot + 1) & 0xFFFF;
            }
            ShaderInfo info;
            if (!fresh || !pipeline_info(dir, name, stage == 1, &info)) {
                free(code);
                continue;
            }
            seen[slot] = h;
            programs++;
            if (shader_translate(code, size, info, g_target, &out)) {
                translated++;
                snprintf(path, sizeof(path), "%s\\%s_%s.hlsl", out_dir, name, stage_name);
                FILE* f = fopen(path, "w");
                if (f) {
                    fputs(out.hlsl.data, f);
                    fclose(f);
                }
            } else {
                // Group by reason, ignoring offsets.
                char reason[160];
                failure_reason(out.error, reason, sizeof(reason));
                u32 k = 0;
                while (k < failure_kinds && strcmp(failures[k].reason, reason) != 0)
                    k++;
                if (k == failure_kinds && failure_kinds < 512) {
                    snprintf(failures[k].reason, sizeof(failures[k].reason), "%s", reason);
                    snprintf(failures[k].example, sizeof(failures[k].example), "%s_%s", name, stage_name);
                    failure_kinds++;
                }
                if (k < failure_kinds)
                    failures[k].count++;
            }
            free(code);
        }
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    out.hlsl.release();
    printf("%u unique programs, %u translated\n", programs, translated);
    for (;;) {
        u32 best = ~0u;
        for (u32 k = 0; k < failure_kinds; k++)
            if (failures[k].count && (best == ~0u || failures[k].count > failures[best].count))
                best = k;
        if (best == ~0u)
            break;
        printf("%6u  %-90s %s\n", failures[best].count, failures[best].reason, failures[best].example);
        failures[best].count = 0;
    }
    return 0;
}

// Translates every program of a runtime dump again: code from <key>.bin, what the translator was told
// from <key>.info (a ShaderInfo of this build). Each failure's error goes to <out dir>.failures.txt (and
// with `verbose` to the console), and the inline samplers of the programs that translate (which the HLSL
// doesn't show) to <out dir>.samplers.txt.
static int retranslate(const char* dir, const char* out_dir, bool verbose) {
    static FailureCount failures[512];
    u32 failure_kinds = 0, programs = 0, translated = 0, older_infos = 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*.info", dir);
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return 1;
    CreateDirectoryA(out_dir, nullptr);
    char list_path[MAX_PATH];
    snprintf(list_path, sizeof(list_path), "%s.failures.txt", out_dir);
    FILE* list = fopen(list_path, "w");
    snprintf(list_path, sizeof(list_path), "%s.samplers.txt", out_dir);
    FILE* sampler_list = fopen(list_path, "w");
    TranslatedShader out = {};
    do {
        char key[32] = {};
        snprintf(key, sizeof(key), "%.16s", fd.cFileName);
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\%s.info", dir, key);
        u32 info_size = 0, size = 0;
        u8* info_bytes = read_file(path, &info_size);
        snprintf(path, sizeof(path), "%s\\%s.bin", dir, key);
        u8* code = read_file(path, &size);
        // Fields are only ever appended to ShaderInfo: older builds' dumps are shorter, and what they
        // lack is zero.
        if (!info_bytes || !code || info_size < offsetof(ShaderInfo, flat_remap) ||
            info_size > sizeof(ShaderInfo)) {
            if (info_bytes && info_size > sizeof(ShaderInfo))
                fprintf(stderr, "%s: dumped by a newer build (info of %u bytes)\n", key, info_size);
            free(info_bytes);
            free(code);
            continue;
        }
        if (info_size < sizeof(ShaderInfo))
            older_infos++;
        ShaderInfo info;
        memset(&info, 0, sizeof(info));
        memcpy(&info, info_bytes, info_size);
        free(info_bytes);
        programs++;
        static const char* const k_stage_names[4] = {"vs", "ps", "cs", "ms"};
        const char* stage = info.stage < 4 ? k_stage_names[info.stage] : "unknown";
        if (shader_translate(code, size, info, g_target, &out)) {
            translated++;
            snprintf(path, sizeof(path), "%s\\%s_%s.hlsl", out_dir, key, stage);
            FILE* f = fopen(path, "w");
            if (f) {
                fputs(out.hlsl.data, f);
                fclose(f);
            }
            for (u32 i = 0; i < out.sampler_count && sampler_list; i++) {
                const InlineSampler& smp = out.samplers[i];
                fprintf(
                    sampler_list,
                    "%s_%s: s%u filter 0x%x address %u %u %u aniso %u compare %u border %u unnormalized %u "
                    "bias %g lod %g..%g\n",
                    key, stage, i, smp.filter, smp.address[0], smp.address[1], smp.address[2],
                    smp.max_anisotropy, smp.comparison, smp.border_color, smp.unnormalized ? 1 : 0,
                    smp.mip_bias, smp.min_lod, smp.max_lod);
            }
        } else {
            if (list)
                fprintf(list, "%s_%s: %s\n", key, stage, out.error);
            if (verbose)
                printf("%s_%s: %s\n", key, stage, out.error);
            char reason[160];
            failure_reason(out.error, reason, sizeof(reason));
            u32 k = 0;
            while (k < failure_kinds && strcmp(failures[k].reason, reason) != 0)
                k++;
            if (k == failure_kinds && failure_kinds < 512) {
                snprintf(failures[k].reason, sizeof(failures[k].reason), "%s", reason);
                snprintf(failures[k].example, sizeof(failures[k].example), "%s_%s", key, stage);
                failure_kinds++;
            }
            if (k < failure_kinds)
                failures[k].count++;
        }
        free(code);
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    if (list)
        fclose(list);
    if (sampler_list)
        fclose(sampler_list);
    out.hlsl.release();
    printf("%u programs, %u translated\n", programs, translated);
    if (older_infos)
        printf("%u programs dumped by an older build (what their info lacks is zero)\n", older_infos);
    for (;;) {
        u32 best = ~0u;
        for (u32 k = 0; k < failure_kinds; k++)
            if (failures[k].count && (best == ~0u || failures[k].count > failures[best].count))
                best = k;
        if (best == ~0u)
            break;
        printf("%6u  %-90s %s\n", failures[best].count, failures[best].reason, failures[best].example);
        failures[best].count = 0;
    }
    return 0;
}

// --- IR front end ------------------------------------------------------------------------------------

// Loads <key>.info and <key>.bin of a runtime dump (as retranslate does). The caller frees *code.
static bool load_dump(const char* dir, const char* key, ShaderInfo* info, u8** code, u32* size) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s.info", dir, key);
    u32 info_size = 0;
    u8* info_bytes = read_file(path, &info_size);
    snprintf(path, sizeof(path), "%s\\%s.bin", dir, key);
    *code = read_file(path, size);
    bool ok = info_bytes && *code && info_size >= offsetof(ShaderInfo, flat_remap) &&
              info_size <= sizeof(ShaderInfo);
    if (ok) {
        memset(info, 0, sizeof(*info));
        memcpy(info, info_bytes, info_size);
    } else {
        free(*code);
        *code = nullptr;
    }
    free(info_bytes);
    return ok;
}

static void count_failure(FailureCount* table, u32* kinds, const char* error, const char* example) {
    char reason[160];
    failure_reason(error, reason, sizeof(reason));
    u32 k = 0;
    while (k < *kinds && strcmp(table[k].reason, reason) != 0)
        k++;
    if (k == *kinds && *kinds < 512) {
        snprintf(table[k].reason, sizeof(table[k].reason), "%s", reason);
        snprintf(table[k].example, sizeof(table[k].example), "%s", example);
        (*kinds)++;
    }
    if (k < *kinds)
        table[k].count++;
}

// Most frequent first; `limit` lines at most.
static void print_failures(FailureCount* table, u32 kinds, u32 limit) {
    for (u32 n = 0; n < limit; n++) {
        u32 best = ~0u;
        for (u32 k = 0; k < kinds; k++)
            if (table[k].count && (best == ~0u || table[k].count > table[best].count))
                best = k;
        if (best == ~0u)
            break;
        printf("%6u  %-90s %s\n", table[best].count, table[best].reason, table[best].example);
        table[best].count = 0;
    }
}

// A message as one CSV field: its commas and line breaks become semicolons.
static void csv_field(char* text) {
    for (char* p = text; *p; p++)
        if (*p == ',' || *p == '\n')
            *p = ';';
}

static f64 seconds_now() {
    static LARGE_INTEGER frequency;
    if (!frequency.QuadPart)
        QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (f64)now.QuadPart / (f64)frequency.QuadPart;
}

// Wave operations (dx.op wave* and quad* calls) in an optimized module: the program's cross-lane traffic,
// which folding (known EXEC, dead SCC, reused ballots) is meant to keep low.
static u32 count_wave_ops(const IrModule* m) {
    u32 n = 0;
    for (u32 b = 0; b < ir_block_count(m); b++)
        for (u32 i = 0; i < ir_inst_count(m, b); i++) {
            IrInstView in = ir_inst(m, b, i);
            if (in.opcode != IR_OP_DXOP)
                continue;
            const DxilOpInfo* op = dxil_op_info(in.aux);
            if (op && (!strncmp(op->op_class, "wave", 4) || !strncmp(op->op_class, "quad", 4)))
                n++;
        }
    return n;
}

// What one way of running the IR front end over a dump came to (ir_all).
struct IrRunStats {
    FailureCount failures[512], verify_failures[512];
    // Failures of programs the HLSL front end translates: gaps that aren't the HLSL's own refusals.
    FailureCount gap_failures[512];
    u32 kinds, verify_kinds, gap_kinds;
    u32 ok, verified, gaps;
    f64 time, max_time;
    char slowest[32];
    u64 built, final_insts, wave_ops;
};

// One program through the IR front end with `options`: counts, timing, ir_verify, wave operations. False if
// translation failed; `error` gets the failure or the ir_verify complaint. `hlsl_ok`: whether the HLSL front
// end translates the program (a failure then counts as a gap).
static bool ir_run(IrRunStats& s, const u8* code, u32 size, const ShaderInfo& info, IrModule* ir,
                   TranslatedShader* out, const IrTranslateOptions* options, const char* key, bool hlsl_ok,
                   IrShaderDesc* desc, f64* elapsed, bool* verified, u32* waves, char* error,
                   u32 error_size) {
    f64 t0 = seconds_now();
    bool ok = shader_translate_ir(code, size, info, g_target, ir, desc, out, options);
    *elapsed = seconds_now() - t0;
    s.time += *elapsed;
    *verified = false;
    *waves = 0;
    error[0] = 0;
    if (!ok) {
        snprintf(error, error_size, "%s", out->error);
        count_failure(s.failures, &s.kinds, out->error, key);
        if (hlsl_ok) {
            s.gaps++;
            count_failure(s.gap_failures, &s.gap_kinds, out->error, key);
        }
        return false;
    }
    s.ok++;
    s.built += desc->insts_built;
    s.final_insts += desc->insts_final;
    *waves = count_wave_ops(ir);
    s.wave_ops += *waves;
    if (*elapsed > s.max_time) {
        s.max_time = *elapsed;
        snprintf(s.slowest, sizeof(s.slowest), "%s", key);
    }
    *verified = ir_verify(ir, error, error_size);
    if (*verified)
        s.verified++;
    else
        count_failure(s.verify_failures, &s.verify_kinds, error, key);
    return true;
}

static void print_ir_run(IrRunStats& s, u32 programs) {
    printf("  %u translate, %u pass ir_verify\n", s.ok, s.verified);
    if (s.ok)
        printf("  translation %.2f ms per program on average, %.2f ms at most (%s)\n"
               "  instructions %llu built, %llu after ir_optimize (%.1f%%), %llu of them wave operations\n",
               s.time * 1e3 / programs, s.max_time * 1e3, s.slowest, (unsigned long long)s.built,
               (unsigned long long)s.final_insts, s.built ? 100.0 * (f64)s.final_insts / (f64)s.built : 0.0,
               (unsigned long long)s.wave_ops);
    if (s.kinds) {
        printf("  failures by reason:\n");
        print_failures(s.failures, s.kinds, 40);
    }
    if (s.gap_kinds) {
        printf("  of them, programs the HLSL front end translates (%u):\n", s.gaps);
        print_failures(s.gap_failures, s.gap_kinds, 20);
    }
    if (s.verify_kinds) {
        printf("  ir_verify failures:\n");
        print_failures(s.verify_failures, s.verify_kinds, 20);
    }
}

// The IR front end over the compute programs of a runtime dump: coverage (and why the others fail) against
// the HLSL front end, and where the two disagree; whether ir_verify accepts the modules, how long
// translation takes, how many instructions ir_optimize leaves and how many of them are wave operations;
// then again with memory instructions stubbed out (IrTranslateOptions), which shows what everything but
// memory covers. A row per program goes to `csv_path` if given.
static int ir_all(const char* dir, const char* csv_path, bool verbose) {
    static IrRunStats real, stubbed;
    static FailureCount hlsl_failures[512];
    u32 hlsl_kinds = 0;
    memset(&real, 0, sizeof(real));
    memset(&stubbed, 0, sizeof(stubbed));
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*.info", dir);
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return 1;
    FILE* csv = csv_path ? fopen(csv_path, "w") : nullptr;
    if (csv)
        fprintf(csv, "key,code_bytes,hlsl_ok,hlsl_us,ir_ok,ir_us,insts_built,insts_final,wave_ops,verified,"
                     "stub_ok,stub_insts_final,error,hlsl_error\n");
    IrModule* ir = ir_create();
    TranslatedShader out = {};
    IrShaderDesc desc;
    IrTranslateOptions stub = {};
    stub.stub_memory = true;
    u32 programs = 0, hlsl_ok = 0;
    // The IR translates what the HLSL refuses: a refusal the IR doesn't mirror.
    u32 ir_only = 0;
    f64 hlsl_time = 0;
    do {
        char key[32] = {};
        snprintf(key, sizeof(key), "%.16s", fd.cFileName);
        ShaderInfo info;
        u8* code = nullptr;
        u32 size = 0;
        if (!load_dump(dir, key, &info, &code, &size))
            continue;
        if (info.stage != SHADER_COMPUTE) {
            free(code);
            continue;
        }
        programs++;
        f64 t0 = seconds_now();
        bool h = shader_translate(code, size, info, g_target, &out);
        f64 hlsl_elapsed = seconds_now() - t0;
        hlsl_time += hlsl_elapsed;
        hlsl_ok += h;
        char hlsl_error[256] = {};
        if (!h) {
            snprintf(hlsl_error, sizeof(hlsl_error), "%s", out.error);
            count_failure(hlsl_failures, &hlsl_kinds, out.error, key);
        }
        f64 elapsed = 0, stub_elapsed = 0;
        bool verified = false, stub_verified = false;
        u32 waves = 0, stub_waves = 0;
        char error[256] = {}, stub_error[256] = {};
        bool r = ir_run(real, code, size, info, ir, &out, nullptr, key, h, &desc, &elapsed, &verified, &waves,
                        error, sizeof(error));
        u32 built = r ? desc.insts_built : 0, final_insts = r ? desc.insts_final : 0;
        if (r && !h) {
            ir_only++;
            printf("%s: the IR front end translates what the HLSL refuses: %s\n", key, hlsl_error);
        }
        bool s = ir_run(stubbed, code, size, info, ir, &out, &stub, key, h, &desc, &stub_elapsed,
                        &stub_verified, &stub_waves, stub_error, sizeof(stub_error));
        if (verbose && (!r || !verified))
            printf("%s: %s\n", key, error);
        if (csv) {
            csv_field(error);
            csv_field(hlsl_error);
            fprintf(csv, "%s,%u,%d,%.0f,%d,%.0f,%u,%u,%u,%d,%d,%u,%s,%s\n", key, size, h, hlsl_elapsed * 1e6,
                    r, elapsed * 1e6, built, final_insts, waves, verified, s, s ? desc.insts_final : 0, error,
                    hlsl_error);
        }
        free(code);
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    if (csv)
        fclose(csv);
    out.hlsl.release();
    ir_destroy(ir);
    printf("%u compute programs: HLSL front end translates %u (%.2f ms per program)\n", programs, hlsl_ok,
           programs ? hlsl_time * 1e3 / programs : 0.0);
    if (hlsl_kinds) {
        printf("HLSL failures:\n");
        print_failures(hlsl_failures, hlsl_kinds, 20);
    }
    printf("IR front end:\n");
    print_ir_run(real, programs);
    printf("  translates what the HLSL refuses: %u\n", ir_only);
    printf("\nIR front end with memory instructions stubbed:\n");
    print_ir_run(stubbed, programs);
    return 0;
}

// One program of a runtime dump through the IR front end, the module as text.
static int ir_dump_one(const char* dir, const char* key, bool stub_memory) {
    ShaderInfo info;
    u8* code = nullptr;
    u32 size = 0;
    if (!load_dump(dir, key, &info, &code, &size)) {
        fprintf(stderr, "cannot load %s\\%s\n", dir, key);
        return 1;
    }
    IrModule* ir = ir_create();
    TranslatedShader out = {};
    IrShaderDesc desc;
    IrTranslateOptions options = {};
    options.stub_memory = stub_memory;
    bool ok = shader_translate_ir(code, size, info, g_target, ir, &desc, &out, &options);
    if (ok) {
        Text text = {};
        ir_dump(ir, &text);
        fputs(text.data ? text.data : "", stdout);
        text.release();
        char error[256];
        if (!ir_verify(ir, error, sizeof(error)))
            fprintf(stderr, "ir_verify: %s\n", error);
        fprintf(stderr, "%u instructions built, %u after ir_optimize; flags 0x%llx, %u resources\n",
                desc.insts_built, desc.insts_final, (unsigned long long)desc.desc.flags,
                desc.desc.resource_count);
    } else {
        fprintf(stderr, "translation failed: %s\n", out.error);
    }
    out.hlsl.release();
    ir_destroy(ir);
    free(code);
    return ok ? 0 : 1;
}

// --- the DXIL backend --------------------------------------------------------------------------------

// A blob over a container we own, for the validator.
struct ContainerBlob : IDxcBlob {
    const DxilBytes* bytes;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDxcBlob)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return bytes->data; }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return bytes->size; }
};

static DxcCreateInstanceProc dxc_entry(const wchar_t* dll) {
    HMODULE module = LoadLibraryW(dll);
    return module ? (DxcCreateInstanceProc)GetProcAddress(module, "DxcCreateInstance") : nullptr;
}

// dxil.dll's verdict on a container; false with its first complaint in `error`.
static bool validate_container(IDxcValidator* validator, const DxilBytes& code, char* error, u32 error_size) {
    ContainerBlob blob;
    blob.bytes = &code;
    IDxcOperationResult* result = nullptr;
    HRESULT status = E_FAIL;
    if (SUCCEEDED(validator->Validate(&blob, DxcValidatorFlags_Default, &result)) && result)
        result->GetStatus(&status);
    if (FAILED(status)) {
        IDxcBlobEncoding* errors = nullptr;
        if (result)
            result->GetErrorBuffer(&errors);
        const char* text = errors ? (const char*)errors->GetBufferPointer() : "";
        u32 length = errors ? (u32)errors->GetBufferSize() : 0;
        u32 n = 0;
        while (n < length && text[n] && text[n] != '\n' && n + 1 < error_size)
            n++;
        snprintf(error, error_size, "validation: %.*s", (int)n, text);
        if (errors)
            errors->Release();
    }
    if (result)
        result->Release();
    return SUCCEEDED(status);
}

// The desktop root signature the emulator gives a compute program (hle/d3d12/root_signature.cpp,
// create_desktop_signature), rebuilt from what the dump keeps: the user data as root constants (b0
// space100, covering the graphics layout, which starts higher), a root SRV/UAV per root descriptor
// (register = parameter index, space100), the descriptor shadow (t0 space101), the program's inline
// samplers as static samplers (s<i> space103) and directly indexed heaps.
static ID3D12RootSignature* emulator_root_signature(ID3D12Device* device, const ShaderInfo& info,
                                                    const TranslatedShader& t, char* error, u32 error_size) {
    u32 end = CONSOLE_FIRST_ROOT_SGPR_COMPUTE;
    for (u32 i = 0; i < info.parameter_count && i < SHADER_MAX_ROOT_PARAMETERS; i++)
        end = info.parameters[i].sgpr + info.parameters[i].dwords;
    end += (info.resource_heap_sgpr != NO_HEAP_SGPR) + (info.sampler_heap_sgpr != NO_HEAP_SGPR);
    u32 graphics_end = end + CONSOLE_FIRST_ROOT_SGPR_GRAPHICS - CONSOLE_FIRST_ROOT_SGPR_COMPUTE;
    D3D12_ROOT_PARAMETER1 params[2 + SHADER_MAX_ROOT_PARAMETERS] = {};
    u32 count = 0;
    D3D12_ROOT_PARAMETER1& user = params[count++];
    user.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    user.Constants.Num32BitValues = (graphics_end + 3) & ~3u;
    user.Constants.RegisterSpace = 100;
    u32 dwords = user.Constants.Num32BitValues;
    for (u32 i = 0; i < info.parameter_count && i < SHADER_MAX_ROOT_PARAMETERS; i++) {
        UserDataKind kind = info.parameters[i].kind;
        if (kind != USER_DATA_ROOT_CBV && kind != USER_DATA_ROOT_SRV && kind != USER_DATA_ROOT_UAV)
            continue;
        D3D12_ROOT_PARAMETER1& p = params[count++];
        p.ParameterType =
            kind == USER_DATA_ROOT_UAV ? D3D12_ROOT_PARAMETER_TYPE_UAV : D3D12_ROOT_PARAMETER_TYPE_SRV;
        p.Descriptor.ShaderRegister = i;
        p.Descriptor.RegisterSpace = 100;
        p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
        dwords += 2;
    }
    if (dwords + 2 <= 64) {
        D3D12_ROOT_PARAMETER1& p = params[count++];
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p.Descriptor.RegisterSpace = SHADER_DESCRIPTOR_SHADOW_SPACE;
        p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
        dwords += 2;
    }
    D3D12_STATIC_SAMPLER_DESC1 samplers[SHADER_MAX_INLINE_SAMPLERS] = {};
    for (u32 k = 0; k < t.sampler_count; k++) {
        const InlineSampler& in = t.samplers[k];
        D3D12_STATIC_SAMPLER_DESC1& d = samplers[k];
        d.Filter = (D3D12_FILTER)in.filter;
        d.AddressU = (D3D12_TEXTURE_ADDRESS_MODE)in.address[0];
        d.AddressV = (D3D12_TEXTURE_ADDRESS_MODE)in.address[1];
        d.AddressW = (D3D12_TEXTURE_ADDRESS_MODE)in.address[2];
        d.MipLODBias = in.mip_bias;
        d.MaxAnisotropy = in.max_anisotropy;
        d.ComparisonFunc = (D3D12_COMPARISON_FUNC)in.comparison;
        d.BorderColor = (D3D12_STATIC_BORDER_COLOR)in.border_color;
        d.MinLOD = in.min_lod;
        d.MaxLOD = in.max_lod;
        d.ShaderRegister = k;
        d.RegisterSpace = SHADER_INLINE_SAMPLER_SPACE;
        d.Flags = in.unnormalized ? D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES : D3D12_SAMPLER_FLAG_NONE;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned = {};
    versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_2;
    versioned.Desc_1_2.NumParameters = count;
    versioned.Desc_1_2.pParameters = params;
    versioned.Desc_1_2.NumStaticSamplers = t.sampler_count;
    versioned.Desc_1_2.pStaticSamplers = samplers;
    versioned.Desc_1_2.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                               D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ID3DBlob* blob = nullptr;
    ID3DBlob* message = nullptr;
    ID3D12RootSignature* root = nullptr;
    if (FAILED(D3D12SerializeVersionedRootSignature(&versioned, &blob, &message)))
        snprintf(error, error_size, "root signature: %s",
                 message ? (const char*)message->GetBufferPointer() : "cannot serialize");
    else if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                IID_PPV_ARGS(&root))))
        snprintf(error, error_size, "root signature: CreateRootSignature failed");
    if (blob)
        blob->Release();
    if (message)
        message->Release();
    return root;
}

// A step of the DXIL backend, timed, with its failures by reason.
struct DxilStep {
    const char* name;
    u32 ok;
    f64 time;
    FailureCount failures[512];
    u32 kinds;
};

static void step_failed(DxilStep& s, const char* error, const char* key, bool verbose) {
    count_failure(s.failures, &s.kinds, error, key);
    if (verbose)
        printf("%s: %s: %s\n", key, s.name, error);
}

// The DXIL backend as the emulator runs it (shader_translate_ir -> dxil_from_ir, the container hash the
// runtime takes) over a runtime dump's compute programs, then what the emulator never does per program:
// dxil.dll validation, and with --pso a compute pipeline on the device with the root signature the
// emulator would give it (the runtime checks the container's flags and bind list against it). With
// --dxc, the programs the IR front end translates are also translated to HLSL and compiled by DXC, for
// the time the backend saves.
static int dxil_all(const char* dir, bool pso, bool dxc, bool verbose) {
    static DxilStep translate = {"IR front end"}, lower = {"DXIL lowering"}, validate = {"validation"},
                    pipeline = {"pipeline"}, compile = {"DXC"};
    DxcCreateInstanceProc dxil_create = dxc_entry(L"dxil.dll");
    DxcCreateInstanceProc dxc_create = dxc ? dxc_entry(L"dxcompiler.dll") : nullptr;
    IDxcValidator* validator = nullptr;
    IDxcCompiler3* compiler = nullptr;
    if (!dxil_create || FAILED(dxil_create(CLSID_DxcValidator, IID_PPV_ARGS(&validator)))) {
        fprintf(stderr, "dxil.dll is missing: cannot validate\n");
        return 1;
    }
    if (dxc && (!dxc_create || FAILED(dxc_create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))) {
        fprintf(stderr, "dxcompiler.dll is missing\n");
        return 1;
    }
    ID3D12Device* device = nullptr;
    DxilHashMode hash = DXIL_HASH_RETAIL;
    if (pso) {
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
            fprintf(stderr, "no D3D12 device\n");
            return 1;
        }
        D3D12_FEATURE_DATA_BYTECODE_BYPASS_HASH_SUPPORTED bypass = {};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_BYTECODE_BYPASS_HASH_SUPPORTED, &bypass,
                                                  sizeof(bypass))) &&
            bypass.Supported)
            hash = DXIL_HASH_BYPASS;
    }
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*.info", dir);
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return 1;
    IrModule* ir = ir_create();
    DxilLowering* lowering = dxil_lowering_create();
    IrShaderDesc* desc = (IrShaderDesc*)calloc(1, sizeof(IrShaderDesc));
    TranslatedShader out = {}, hlsl = {};
    DxilBytes code;
    u32 programs = 0;
    u64 dxil_bytes = 0, dxc_bytes = 0;
    f64 max_build = 0;
    char slowest[32] = {};
    do {
        char key[32] = {};
        snprintf(key, sizeof(key), "%.16s", fd.cFileName);
        ShaderInfo info;
        u8* bytes = nullptr;
        u32 size = 0;
        if (!load_dump(dir, key, &info, &bytes, &size))
            continue;
        if (info.stage != SHADER_COMPUTE) {
            free(bytes);
            continue;
        }
        programs++;
        char error[256] = {};
        f64 t0 = seconds_now();
        bool ok = shader_translate_ir(bytes, size, info, g_target, ir, desc, &out);
        f64 t1 = seconds_now();
        translate.time += t1 - t0;
        if (!ok)
            step_failed(translate, out.error, key, verbose);
        if (ok) {
            translate.ok++;
            code.clear();
            ok = dxil_from_ir(lowering, ir, desc->desc, hash, &code, error, sizeof(error));
            f64 t2 = seconds_now();
            lower.time += t2 - t1;
            if (t2 - t0 > max_build) {
                max_build = t2 - t0;
                snprintf(slowest, sizeof(slowest), "%s", key);
            }
            if (!ok)
                step_failed(lower, error, key, verbose);
        }
        if (ok) {
            lower.ok++;
            dxil_bytes += code.size;
            f64 t2 = seconds_now();
            ok = validate_container(validator, code, error, sizeof(error));
            validate.time += seconds_now() - t2;
            if (!ok)
                step_failed(validate, error, key, verbose);
        }
        if (ok) {
            validate.ok++;
            if (device) {
                f64 t3 = seconds_now();
                ID3D12RootSignature* root = emulator_root_signature(device, info, out, error, sizeof(error));
                ID3D12PipelineState* state = nullptr;
                if (root) {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
                    pd.pRootSignature = root;
                    pd.CS = {code.data, code.size};
                    HRESULT hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&state));
                    if (FAILED(hr))
                        snprintf(error, sizeof(error), "CreateComputePipelineState failed (0x%08lx)",
                                 (unsigned long)hr);
                }
                pipeline.time += seconds_now() - t3;
                if (state) {
                    pipeline.ok++;
                    state->Release();
                } else {
                    step_failed(pipeline, error, key, verbose);
                }
                if (root)
                    root->Release();
            }
            if (compiler) {
                f64 t4 = seconds_now();
                bool translated = shader_translate(bytes, size, info, g_target, &hlsl);
                IDxcResult* result = nullptr;
                IDxcBlob* object = nullptr;
                HRESULT status = E_FAIL;
                if (translated) {
                    DxcBuffer source = {hlsl.hlsl.data, hlsl.hlsl.length, DXC_CP_UTF8};
                    const wchar_t* args[] = {L"-E",     L"main",          L"-T",
                                             L"cs_6_6", L"-O3",           L"-HV",
                                             L"2021",   L"-Qstrip_debug", L"-Qstrip_reflect"};
                    if (SUCCEEDED(compiler->Compile(&source, args, ARRAY_COUNT(args), nullptr,
                                                    IID_PPV_ARGS(&result))))
                        result->GetStatus(&status);
                    if (SUCCEEDED(status))
                        result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
                }
                compile.time += seconds_now() - t4;
                if (object) {
                    compile.ok++;
                    dxc_bytes += object->GetBufferSize();
                    object->Release();
                } else {
                    step_failed(compile, translated ? "the HLSL does not compile" : hlsl.error, key, verbose);
                }
                if (result)
                    result->Release();
            }
        }
        free(bytes);
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    printf("%u compute programs (container hash: %s)\n", programs,
           hash == DXIL_HASH_BYPASS ? "bypass" : "retail");
    printf("  IR front end translates %u (%.2f ms per program)\n", translate.ok,
           programs ? translate.time * 1e3 / programs : 0.0);
    printf("  DXIL lowering writes %u (%.3f ms per program, %.1f KiB on average); the slowest build %.2f ms "
           "(%s)\n",
           lower.ok, translate.ok ? lower.time * 1e3 / translate.ok : 0.0,
           lower.ok ? (f64)dxil_bytes / lower.ok / 1024.0 : 0.0, max_build * 1e3, slowest);
    printf("  dxil.dll validates %u (%.2f ms per program)\n", validate.ok,
           lower.ok ? validate.time * 1e3 / lower.ok : 0.0);
    if (device)
        printf("  compute pipelines created with the emulator's root signature: %u (%.2f ms per program)\n",
               pipeline.ok, validate.ok ? pipeline.time * 1e3 / validate.ok : 0.0);
    if (compiler)
        printf(
            "  for comparison, HLSL + DXC: %u of them compile (%.2f ms per program, %.1f KiB on average)\n",
            compile.ok, validate.ok ? compile.time * 1e3 / validate.ok : 0.0,
            compile.ok ? (f64)dxc_bytes / compile.ok / 1024.0 : 0.0);
    DxilStep* steps[] = {&translate, &lower, &validate, &pipeline, &compile};
    for (u32 i = 0; i < ARRAY_COUNT(steps); i++) {
        if (!steps[i]->kinds)
            continue;
        printf("%s failures:\n", steps[i]->name);
        print_failures(steps[i]->failures, steps[i]->kinds, 30);
    }
    out.hlsl.release();
    hlsl.hlsl.release();
    code.release();
    free(desc);
    dxil_lowering_destroy(lowering);
    ir_destroy(ir);
    if (compiler)
        compiler->Release();
    validator->Release();
    if (device)
        device->Release();
    return 0;
}

// --- pipelines ---------------------------------------------------------------------------------------

// Distinct values (as text) with how many pipelines have each, for the pipelines report.
struct Tally {
    const char* title;
    u32 used;
    u32 dropped; // values past the table's capacity
    struct Entry {
        char text[128];
        char example[40];
        u32 count;
    } entries[256];
};

static void tally(Tally* t, const char* example, const char* format, ...) {
    char text[128];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    u32 i = 0;
    while (i < t->used && strcmp(t->entries[i].text, text) != 0)
        i++;
    if (i == t->used) {
        if (t->used == ARRAY_COUNT(t->entries)) {
            t->dropped++;
            return;
        }
        Tally::Entry& e = t->entries[t->used++];
        snprintf(e.text, sizeof(e.text), "%s", text);
        snprintf(e.example, sizeof(e.example), "%s", example);
        e.count = 0;
    }
    t->entries[i].count++;
}

// Most common first; empties the tally.
static void print_tally(Tally* t) {
    if (!t->used)
        return;
    printf("\n%s:\n", t->title);
    for (;;) {
        u32 best = ~0u;
        for (u32 i = 0; i < t->used; i++)
            if (t->entries[i].count && (best == ~0u || t->entries[i].count > t->entries[best].count))
                best = i;
        if (best == ~0u)
            break;
        printf("%8u  %-90s %s\n", t->entries[best].count, t->entries[best].text, t->entries[best].example);
        t->entries[best].count = 0;
    }
    if (t->dropped)
        printf("%8u  (more distinct values than listed)\n", t->dropped);
}

static bool file_exists(const char* path) {
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

// Which hardware stages of a dumped pipeline have code (a bit per stage: PS, VS, GS, ES, HS, LS, FS).
// `base` is the pipeline's name: pNNNNN for _g_packet.bin dumps (vertex and pixel shaders only), pNNN_mSS
// for _packet.bin dumps.
static u32 dumped_stages(const char* dir, const char* base, bool g_dump) {
    char path[MAX_PATH];
    u32 mask = 0;
    if (g_dump) {
        static const char* const k_names[2] = {"ps", "vs"};
        for (u32 i = 0; i < 2; i++) {
            snprintf(path, sizeof(path), "%s\\%s_%s_code.bin", dir, base, k_names[i]);
            if (file_exists(path))
                mask |= 1u << i;
        }
        return mask;
    }
    for (u32 i = 0; i < 7; i++) {
        snprintf(path, sizeof(path), "%s\\%s_stage%u_code.bin", dir, base, i);
        if (file_exists(path))
            mask |= 1u << i;
    }
    return mask;
}

static u32 packet_u32(const u8* packet, u32 size, u32 offset) {
    u32 v = 0;
    if (offset + 4 <= size)
        memcpy(&v, packet + offset, 4);
    return v;
}

static int pipelines(const char* dir) {
    static Tally failures, configs, stages, swaps, vertex_out, mesh_shapes, mesh_lds, mesh_unknown,
        geometry_other;
    failures.title = "not parsed";
    configs.title = "configurations (PACKET_CONFIG bits 1:0)";
    stages.title = "stages with code";
    swaps.title = "vertex pipelines whose +60 and +80 user SGPR counts differ";
    vertex_out.title = "PA_CL_VS_OUT_CNTL by kind of pipeline";
    mesh_shapes.title =
        "mesh pipelines: threads, vertices, primitives, user SGPRs (GS, PS), PA_CL_VS_OUT_CNTL, "
        "topology type";
    mesh_lds.title = "mesh pipelines: LDS bytes";
    mesh_unknown.title = "mesh pipelines: VGT_GS_ONCHIP_CNTL and packet dwords +116 +120 +168";
    geometry_other.title = "geometry-stage pipelines that aren't mesh pipelines (stages, input elements)";
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*_packet.bin", dir);
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "no files match %s\n", pattern);
        return 1;
    }
    u32 total = 0, parsed = 0, mesh = 0, vs_changed = 0, ps_changed = 0, with_vs = 0, with_ps = 0;
    do {
        // pNNNNN_g_packet.bin or pNNN_mSS_packet.bin; compute pipelines (_c_packet.bin) are skipped.
        char base[64];
        usize n = strlen(fd.cFileName) - strlen("_packet.bin");
        if (n < 2 || n >= sizeof(base))
            continue;
        memcpy(base, fd.cFileName, n);
        base[n] = 0;
        if (strcmp(base + n - 2, "_c") == 0)
            continue;
        bool g_dump = strcmp(base + n - 2, "_g") == 0;
        if (g_dump)
            base[n - 2] = 0;
        char path[MAX_PATH];
        u32 packet_size = 0, meta_size = 0;
        snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
        u8* packet = read_file(path, &packet_size);
        snprintf(path, sizeof(path), g_dump ? "%s\\%s_g_meta.bin" : "%s\\%s_meta.bin", dir, base);
        u8* meta = read_file(path, &meta_size);
        total++;
        ConsoleGraphicsShaders g = {};
        if (!packet || !meta || !console_parse_graphics(packet, packet_size, meta, meta_size, &g)) {
            tally(&failures, base, "%s", !packet || !meta ? "packet or metadata missing" : g.error);
            free(packet);
            free(meta);
            continue;
        }
        parsed++;
        u32 mask = dumped_stages(dir, base, g_dump);
        bool has_ps = mask & 1, has_vs = (mask >> 1) & 1, has_gs = (mask >> 2) & 1;
        tally(&configs, base, "config %u", g.config);
        tally(&stages, base, "%s%s%s%s", has_ps ? "PS " : "", has_vs ? "VS " : "", has_gs ? "GS " : "",
              mask & ~7u ? "others" : "");
        // Vertex pipelines were read with +60 as the pixel shader's user SGPR count and +80 as the vertex
        // shader's before: only those where the two differ change.
        u32 at60 = (packet_u32(packet, packet_size, PACKET_VS_RSRC2) >> 1) & 31;
        u32 at80 = (packet_u32(packet, packet_size, PACKET_PS_RSRC2) >> 1) & 31;
        with_vs += has_vs && !g.geometry;
        with_ps += has_ps && !g.geometry;
        if (at60 != at80 && !g.geometry) {
            vs_changed += has_vs;
            ps_changed += has_ps;
            tally(&swaps, base, "+60 %2u +80 %2u, %s%s%s", at60, at80, has_vs ? "VS " : "",
                  has_ps ? "PS " : "", has_gs ? "GS" : "");
        }
        bool is_mesh = console_mesh_pipeline(g, has_gs, (mask & ~5u) != 0);
        tally(&vertex_out, base, "%-10s 0x%08x",
              is_mesh      ? "mesh"
              : g.geometry ? "geometry"
                           : "vertex",
              g.vs_out_cntl);
        if (is_mesh) {
            mesh++;
            tally(&mesh_shapes, base, "%3u %3u %3u  gs %2u ps %2u  0x%08x  topology %u", g.mesh_threads,
                  g.mesh_max_vertices, g.mesh_max_primitives, g.gs_user_sgprs, g.ps_user_sgprs, g.vs_out_cntl,
                  g.primitive_topology_type);
            tally(&mesh_lds, base, "%6u", g.mesh_lds_bytes);
            tally(&mesh_unknown, base, "0x%08x  0x%08x 0x%08x 0x%08x", g.gs_onchip, g.gs_unknown[0],
                  g.gs_unknown[1], g.gs_unknown[2]);
        } else if (g.geometry) {
            tally(&geometry_other, base, "stages 0x%02x, %u input elements", mask, g.element_count);
        }
        free(packet);
        free(meta);
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    printf("%u graphics pipelines, %u parsed, %u mesh pipelines\n", total, parsed, mesh);
    printf("vertex pipelines' user SGPR counts that changed register (+60 and +80 differ): %u of %u vertex "
           "shaders, %u of %u pixel shaders\n",
           vs_changed, with_vs, ps_changed, with_ps);
    Tally* all[] = {&failures,    &configs,  &stages,       &swaps,         &vertex_out,
                    &mesh_shapes, &mesh_lds, &mesh_unknown, &geometry_other};
    for (u32 i = 0; i < ARRAY_COUNT(all); i++)
        print_tally(all[i]);
    return 0;
}

int main(int argc, char** argv) {
    rdna_init();
    if (argc >= 4 && strcmp(argv[1], "--wave") == 0) {
        g_target.wave_min = (u8)atoi(argv[2]);
        g_target.wave_max = (u8)atoi(argv[3]);
        argv += 3;
        argc -= 3;
    }
    if (argc >= 3 && strcmp(argv[1], "disasm") == 0)
        return disasm(argv[2]);
    if (argc >= 5 && strcmp(argv[1], "translate") == 0)
        return translate_one(argv[2], argv[3], argv[4]);
    if (argc >= 4 && strcmp(argv[1], "translate-all") == 0)
        return translate_all(argv[2], argv[3]);
    if (argc >= 3 && strcmp(argv[1], "stats") == 0)
        return stats(argv[2], argc >= 4 ? argv[3] : nullptr);
    if (argc >= 4 && strcmp(argv[1], "retranslate") == 0)
        return retranslate(argv[2], argv[3], argc >= 5 && strcmp(argv[4], "-v") == 0);
    if (argc >= 3 && strcmp(argv[1], "pipelines") == 0)
        return pipelines(argv[2]);
    if (argc >= 3 && strcmp(argv[1], "ir-all") == 0) {
        const char* csv = nullptr;
        bool verbose = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "-v") == 0)
                verbose = true;
            else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc)
                csv = argv[++i];
        }
        return ir_all(argv[2], csv, verbose);
    }
    if (argc >= 4 && strcmp(argv[1], "ir-dump") == 0)
        return ir_dump_one(argv[2], argv[3], argc >= 5 && strcmp(argv[4], "--stub-memory") == 0);
    if (argc >= 3 && strcmp(argv[1], "dxil-all") == 0) {
        bool pso = false, dxc = false, verbose = false;
        for (int i = 3; i < argc; i++) {
            pso |= strcmp(argv[i], "--pso") == 0;
            dxc |= strcmp(argv[i], "--dxc") == 0;
            verbose |= strcmp(argv[i], "-v") == 0;
        }
        return dxil_all(argv[2], pso, dxc, verbose);
    }
    fprintf(stderr,
            "usage: shader_tool [--wave <min> <max>] disasm <code.bin> | stats <dir> [filter] | "
            "translate <dir> <pipeline> <vs|ps> | translate-all <dir> <out> | retranslate <dir> <out> | "
            "pipelines <dir> | ir-all <dir> [-v] [-o <csv>] | ir-dump <dir> <key> [--stub-memory] | "
            "dxil-all <dir> [--pso] [--dxc] [-v]\n");
    return 1;
}
