// (LSG6) dxbc_spirv.h says what and why. Three parts: the container and its SHEX chunk read into instructions with their
// operands (parse); a small SPIR-V module writer (Module); and the translation of each instruction (Translator).
#include "dxbc_spirv.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>

namespace dxbc_spirv {
namespace {

// ---- the bytecode ----

enum : uint32_t {   // shader model 5 opcodes used here (d3d11tokenizedprogramformat.hpp)
    kAdd = 0, kAnd = 1, kBreak = 2, kDiv = 14, kDp2 = 15, kDp3 = 16, kDp4 = 17, kElse = 18, kEndIf = 21, kEq = 24, kExp = 25,
    kFrc = 26, kFtoI = 27, kFtoU = 28, kGe = 29, kIAdd = 30, kIf = 31, kIEq = 32, kIGe = 33, kILt = 34, kIMad = 35, kIMax = 36,
    kIMin = 37, kIMul = 38, kINe = 39, kINeg = 40, kIShl = 41, kIShr = 42, kItoF = 43, kLd = 45, kLog = 47, kLt = 49, kMad = 50,
    kMin = 51, kMax = 52, kCustomData = 53, kMov = 54, kMovc = 55, kMul = 56, kNe = 57, kNot = 59, kOr = 60, kResInfo = 61,
    kRet = 62, kRoundNe = 64, kRoundNi = 65, kRoundPi = 66, kRoundZ = 67, kRsq = 68, kSampleL = 72, kSqrt = 75, kUDiv = 78,
    kULt = 79, kUGe = 80, kUMad = 82, kUMax = 83, kUMin = 84, kUShr = 85, kUtoF = 86, kXor = 87,
    kDclResource = 88, kDclConstantBuffer = 89, kDclSampler = 90, kDclInput = 95, kDclTemps = 104, kDclGlobalFlags = 106,
    kRcp = 129, kUBfe = 138, kBfi = 140, kDclThreadGroup = 155, kDclUavTyped = 156, kDclTgsmStructured = 160,
    kLdStructured = 167, kStoreStructured = 168, kStoreUavTyped = 164, kSync = 190,
};
enum : uint32_t {   // operand types
    kTemp = 0, kImm32 = 4, kSampler = 6, kResource = 7, kCBuffer = 8, kIcb = 9, kNull = 13, kUav = 30, kTgsm = 31,
    kThreadId = 32, kGroupId = 33, kThreadInGroup = 34, kThreadInGroupFlat = 36,
};

struct Operand {
    uint32_t type = kNull, comps = 0;
    uint32_t mask = 0;                 // (a destination's components; a source read in mask mode reads them in place)
    uint8_t swz[4] = {0, 1, 2, 3};
    uint32_t mod = 0;                  // 1 negated, 2 absolute, 3 both
    bool half = false;                 // min16float
    uint32_t imm[4] = {};              // (a literal's words)
    uint32_t dims = 0;
    uint32_t index[3] = {};            // (immediate parts of its indices)
    std::shared_ptr<Operand> rel[3];   // (a register added to an index)
};

struct Instruction {
    uint32_t op = 0, controls = 0;   // (controls: bits 11..23 of the opcode token)
    bool saturate = false;
    int offset[3] = {};              // (sample_l and ld: aoffimmi)
    std::vector<Operand> o;
};

class Reader {
public:
    Reader(const uint32_t* t, size_t n) : t_(t), n_(n) {}
    bool ok() const { return ok_; }
    uint32_t next() {
        if (at_ >= n_) { ok_ = false; return 0; }
        return t_[at_++];
    }
    size_t at() const { return at_; }
    size_t left() const { return at_ < n_ ? n_ - at_ : 0; }
    void seek(size_t a) { at_ = a; }
    bool operand(Operand& o) {
        const uint32_t tok = next();
        o.comps = (tok & 3) == 0 ? 0 : (tok & 3) == 1 ? 1 : (tok & 3) == 2 ? 4 : 99;
        if (o.comps == 99) return ok_ = false;
        o.type = tok >> 12 & 0xff;
        if (o.comps == 4) {
            const uint32_t sel = tok >> 2 & 3;
            if (sel == 0) {
                o.mask = tok >> 4 & 0xf;
            } else if (sel == 1) {
                for (int i = 0; i < 4; i++) o.swz[i] = (uint8_t)(tok >> (4 + 2 * i) & 3);
                o.mask = 0xf;
            } else {
                const uint8_t c = (uint8_t)(tok >> 4 & 3);
                for (int i = 0; i < 4; i++) o.swz[i] = c;
                o.mask = 0xf;
            }
        } else if (o.comps == 1) {
            o.mask = 1;
            for (int i = 0; i < 4; i++) o.swz[i] = 0;
        }
        o.dims = tok >> 20 & 3;
        if (tok >> 31) {
            uint32_t ext = next();
            for (;;) {
                if ((ext & 0x3f) == 1) {
                    o.mod = ext >> 6 & 0xff;
                    o.half = (ext >> 14 & 7) == 1;
                } else if ((ext & 0x3f) != 0) {
                    return ok_ = false;
                }
                if (!(ext >> 31)) break;
                ext = next();
            }
        }
        if (o.type == kImm32) {
            for (uint32_t i = 0; i < o.comps; i++) o.imm[i] = next();
            if (o.comps == 1) o.imm[1] = o.imm[2] = o.imm[3] = o.imm[0];
            return ok_;
        }
        for (uint32_t d = 0; d < o.dims; d++) {
            const uint32_t rep = tok >> (22 + 3 * d) & 7;
            if (rep == 0 || rep == 3) o.index[d] = next();
            if (rep == 2 || rep == 3) {
                o.rel[d] = std::make_shared<Operand>();
                if (!operand(*o.rel[d])) return false;
            }
            if (rep == 1 || rep == 4) return ok_ = false;   // (64-bit indices: none here)
        }
        return ok_;
    }
private:
    const uint32_t* t_;
    size_t n_, at_ = 0;
    bool ok_ = true;
};

// ---- a SPIR-V module ----

enum : uint32_t {   // the SPIR-V opcodes used
    OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14, OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
    OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25, OpTypeSampler = 26,
    OpTypeSampledImage = 27, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33,
    OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43, OpConstantComposite = 44, OpFunction = 54, OpFunctionEnd = 56,
    OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72, OpVectorShuffle = 79,
    OpCompositeConstruct = 80, OpCompositeExtract = 81, OpSampledImage = 86, OpImageSampleExplicitLod = 88, OpImageFetch = 95,
    OpImageWrite = 99, OpImageQuerySizeLod = 103, OpImageQuerySize = 104, OpImageQueryLevels = 106, OpConvertFToU = 109, OpConvertFToS = 110,
    OpConvertSToF = 111, OpConvertUToF = 112, OpFConvert = 115, OpBitcast = 124, OpSNegate = 126, OpFNegate = 127, OpIAdd = 128,
    OpFAdd = 129, OpISub = 130, OpIMul = 132, OpFMul = 133, OpUDiv = 134, OpFDiv = 136, OpUMod = 137, OpDot = 148,
    OpSMulExtended = 152, OpLogicalNot = 168, OpSelect = 169, OpIEqual = 170, OpINotEqual = 171, OpUGreaterThanEqual = 174,
    OpSGreaterThanEqual = 175, OpULessThan = 176, OpSLessThan = 177, OpFOrdEqual = 180, OpFUnordNotEqual = 183,
    OpFOrdLessThan = 184, OpFOrdGreaterThanEqual = 190, OpShiftRightLogical = 194, OpShiftRightArithmetic = 195,
    OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199, OpNot = 200, OpControlBarrier = 224,
    OpMemoryBarrier = 225, OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249, OpBranchConditional = 250, OpReturn = 253,
};
enum : uint32_t {   // GLSL.std.450
    GlslRoundEven = 2, GlslTrunc = 3, GlslFAbs = 4, GlslSAbs = 5, GlslFloor = 8, GlslCeil = 9, GlslFract = 10, GlslExp2 = 29,
    GlslLog2 = 30, GlslSqrt = 31, GlslInverseSqrt = 32, GlslFMin = 37, GlslUMin = 38, GlslSMin = 39, GlslFMax = 40, GlslUMax = 41,
    GlslSMax = 42, GlslFClamp = 43,
};
enum : uint32_t { kFunctionStorage = 7, kPrivateStorage = 6, kWorkgroupStorage = 4, kUniformStorage = 2, kUniformConstant = 0, kInputStorage = 1 };

class Module {
public:
    std::vector<uint32_t> caps, decos, globals, body;
    uint32_t bound = 1;
    uint32_t id() { return bound++; }
    static void put(std::vector<uint32_t>& to, uint32_t op, const std::vector<uint32_t>& w) {
        to.push_back((uint32_t)(w.size() + 1) << 16 | op);
        to.insert(to.end(), w.begin(), w.end());
    }
    /// A type or constant, made once
    uint32_t global(uint32_t op, std::vector<uint32_t> w, bool result_first = true) {
        std::vector<uint32_t> key = w;
        key.insert(key.begin(), op);
        if (auto f = known_.find(key); f != known_.end()) return f->second;
        const uint32_t r = id();
        if (result_first) w.insert(w.begin(), r);
        else w.insert(w.begin() + 1, r);   // (constants: the type first, then the result)
        put(globals, op, w);
        known_[key] = r;
        return r;
    }
    uint32_t type_void() { return global(OpTypeVoid, {}); }
    uint32_t type_bool() { return global(OpTypeBool, {}); }
    uint32_t type_int(bool sign) { return global(OpTypeInt, {32, sign ? 1u : 0u}); }
    uint32_t type_float(uint32_t bits) { return global(OpTypeFloat, {bits}); }
    uint32_t type_vector(uint32_t of, uint32_t n) { return n == 1 ? of : global(OpTypeVector, {of, n}); }
    uint32_t type_pointer(uint32_t storage, uint32_t of) { return global(OpTypePointer, {storage, of}); }
    uint32_t constant(uint32_t type, uint32_t bits) { return global(OpConstant, {type, bits}, false); }
    uint32_t composite(uint32_t type, const std::vector<uint32_t>& parts) {
        std::vector<uint32_t> w{type};
        w.insert(w.end(), parts.begin(), parts.end());
        return global(OpConstantComposite, w, false);
    }
    /// An instruction of the function with a result
    uint32_t op(uint32_t code, uint32_t type, std::vector<uint32_t> w) {
        const uint32_t r = id();
        w.insert(w.begin(), {type, r});
        put(body, code, w);
        return r;
    }
    void op0(uint32_t code, const std::vector<uint32_t>& w) { put(body, code, w); }
    uint32_t glsl(uint32_t type, uint32_t which, std::vector<uint32_t> args) {
        args.insert(args.begin(), {glsl_set, which});
        return op(OpExtInst, type, args);
    }
    void decorate(uint32_t target, uint32_t what, std::vector<uint32_t> args = {}) {
        args.insert(args.begin(), {target, what});
        put(decos, OpDecorate, args);
    }
    /// A variable of its own (never shared, as global() would share equal ones)
    uint32_t variable(uint32_t pointer, uint32_t storage, uint32_t init = 0) {
        const uint32_t r = id();
        if (init) put(globals, OpVariable, {pointer, r, storage, init});
        else put(globals, OpVariable, {pointer, r, storage});
        return r;
    }
    uint32_t glsl_set = 0;
private:
    std::map<std::vector<uint32_t>, uint32_t> known_;
};

void put_string(std::vector<uint32_t>& w, const char* s) {
    const size_t n = strlen(s) + 1;
    for (size_t i = 0; i < n; i += 4) {
        uint32_t v = 0;
        for (size_t j = 0; j < 4 && i + j < n; j++) v |= (uint32_t)(uint8_t)s[i + j] << (8 * j);
        w.push_back(v);
    }
}

/// f32 bits to the nearest f16 (ties to even), as the GPU converts
uint16_t to_half(uint32_t f) {
    const uint32_t sign = f >> 16 & 0x8000, exp = f >> 23 & 0xff, man = f & 0x7fffff;
    if (exp == 0xff) return (uint16_t)(sign | 0x7c00 | (man ? 0x200 | man >> 13 : 0));
    const int e = (int)exp - 127 + 15;
    if (e >= 31) return (uint16_t)(sign | 0x7c00);
    if (e <= 0) {
        if (e < -10) return (uint16_t)sign;
        const uint32_t m = man | 0x800000;
        const int shift = 14 - e;
        uint32_t h = m >> shift;
        const uint32_t rest = m & ((1u << shift) - 1), halfway = 1u << (shift - 1);
        if (rest > halfway || (rest == halfway && (h & 1))) h++;
        return (uint16_t)(sign | h);
    }
    uint32_t h = (uint32_t)e << 10 | man >> 13;
    const uint32_t rest = man & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (h & 1))) h++;
    return (uint16_t)(sign | h);
}

// ---- the translation ----

enum class T : uint8_t { F32, F16, U32, I32, Bool };
struct Val {
    uint32_t id = 0;
    T t = T::U32;
    uint32_t n = 1;
};

class Translator {
public:
    Translator(const Options& opt) : opt_(opt) {}
    bool run(const uint32_t* tokens, size_t count, std::vector<uint32_t>& out, std::string& why, Info* info);

private:
    // types
    uint32_t scalar(T t) {
        switch (t) {
        case T::F32: return m_.type_float(32);
        case T::F16: half_used_ = true; return m_.type_float(16);
        case T::U32: return m_.type_int(false);
        case T::I32: return m_.type_int(true);
        default: return m_.type_bool();
        }
    }
    uint32_t type(T t, uint32_t n) { return m_.type_vector(scalar(t), n); }
    uint32_t konst(T t, uint32_t bits) {
        if (t == T::F16) return m_.constant(scalar(T::F16), to_half(bits));
        if (t == T::Bool) return m_.global(bits ? OpConstantTrue : OpConstantFalse, {m_.type_bool()}, false);
        return m_.constant(scalar(t), bits);
    }
    uint32_t konst_vec(T t, const uint32_t* bits, uint32_t n) {
        if (n == 1) return konst(t, bits[0]);
        std::vector<uint32_t> parts;
        for (uint32_t i = 0; i < n; i++) parts.push_back(konst(t, bits[i]));
        return m_.composite(type(t, n), parts);
    }
    Val splat(Val v, uint32_t n) {
        if (n == v.n) return v;
        std::vector<uint32_t> w(n, v.id);
        return {m_.op(OpCompositeConstruct, type(v.t, n), w), v.t, n};
    }
    Val extract(Val v, uint32_t c) {
        if (v.n == 1) return v;
        return {m_.op(OpCompositeExtract, scalar(v.t), {v.id, c}), v.t, 1};
    }
    Val shuffle(Val v, const std::vector<uint32_t>& comps) {
        if (comps.size() == 1) return extract(v, comps[0]);
        if (v.n == comps.size()) {
            bool same = true;
            for (uint32_t i = 0; i < comps.size(); i++) same = same && comps[i] == i;
            if (same) return v;
        }
        std::vector<uint32_t> w{v.id, v.id};
        w.insert(w.end(), comps.begin(), comps.end());
        return {m_.op(OpVectorShuffle, type(v.t, (uint32_t)comps.size()), w), v.t, (uint32_t)comps.size()};
    }
    /// The same numbers in another type: bits kept (32-bit kinds), or converted (f16 <-> f32)
    Val as(Val v, T to) {
        if (v.t == to) return v;
        if (v.t == T::F16 && to == T::F32) return {m_.op(OpFConvert, type(T::F32, v.n), {v.id}), T::F32, v.n};
        if (v.t == T::F32 && to == T::F16) return {m_.op(OpFConvert, type(T::F16, v.n), {v.id}), T::F16, v.n};
        if (v.t == T::F16) return as(as(v, T::F32), to);
        if (to == T::F16) return as(as(v, T::F32), T::F16);
        return {m_.op(OpBitcast, type(to, v.n), {v.id}), to, v.n};
    }
    Val bits_of(Val v) { return as(v, T::U32); }

    uint32_t reg_pointer(uint32_t r, uint32_t c) {
        return m_.op(OpAccessChain, m_.type_pointer(kFunctionStorage, scalar(T::U32)), {temps_[r], m_.constant(scalar(T::U32), c)});
    }

    /// An operand's words for the components `comps` (each 0..3, through its swizzle), as u32
    bool fetch(const Operand& o, const std::vector<uint32_t>& comps, Val& out) {
        std::vector<uint32_t> phys;
        for (uint32_t c : comps) phys.push_back(o.comps == 1 ? 0 : o.swz[c & 3]);
        switch (o.type) {
        case kImm32: {
            uint32_t b[4];
            for (size_t i = 0; i < phys.size(); i++) b[i] = o.imm[phys[i]];
            out = {konst_vec(T::U32, b, (uint32_t)phys.size()), T::U32, (uint32_t)phys.size()};
            return true;
        }
        case kTemp: {
            if (o.index[0] >= temps_.size()) return fail("a register past dcl_temps");
            const Val all{m_.op(OpLoad, type(T::U32, 4), {temps_[o.index[0]]}), T::U32, 4};
            out = shuffle(all, phys);
            return true;
        }
        case kCBuffer: {
            auto cb = cbuffers_.find(o.index[0]);
            if (cb == cbuffers_.end()) return fail("an undeclared constant buffer");
            uint32_t at = m_.constant(scalar(T::U32), o.index[1]);
            if (o.rel[1]) {
                Val r;
                if (!fetch(*o.rel[1], {0}, r)) return false;
                at = m_.op(OpIAdd, scalar(T::U32), {at, r.id});
            }
            const uint32_t p = m_.op(OpAccessChain, m_.type_pointer(kUniformStorage, type(T::U32, 4)), {cb->second, m_.constant(scalar(T::U32), 0), at});
            out = shuffle({m_.op(OpLoad, type(T::U32, 4), {p}), T::U32, 4}, phys);
            return true;
        }
        case kIcb: {
            if (!icb_) return fail("an immediate constant buffer that was not declared");
            uint32_t at = m_.constant(scalar(T::U32), o.index[0]);
            if (o.rel[0]) {
                Val r;
                if (!fetch(*o.rel[0], {0}, r)) return false;
                at = m_.op(OpIAdd, scalar(T::U32), {at, r.id});
            }
            const uint32_t p = m_.op(OpAccessChain, m_.type_pointer(kPrivateStorage, type(T::U32, 4)), {icb_, at});
            out = shuffle({m_.op(OpLoad, type(T::U32, 4), {p}), T::U32, 4}, phys);
            return true;
        }
        case kThreadId: case kGroupId: case kThreadInGroup: {
            const uint32_t var = builtin(o.type);
            const Val v{m_.op(OpLoad, type(T::U32, 3), {var}), T::U32, 3};
            std::vector<uint32_t> parts;
            for (uint32_t p : phys) parts.push_back(p < 3 ? extract(v, p).id : m_.constant(scalar(T::U32), 0));
            out = parts.size() == 1 ? Val{parts[0], T::U32, 1} : Val{m_.op(OpCompositeConstruct, type(T::U32, (uint32_t)parts.size()), parts), T::U32, (uint32_t)parts.size()};
            return true;
        }
        case kThreadInGroupFlat: {
            const Val v{m_.op(OpLoad, scalar(T::U32), {builtin(o.type)}), T::U32, 1};
            out = splat(v, (uint32_t)phys.size());
            return true;
        }
        default: return fail("a source operand of type " + std::to_string(o.type));
        }
    }
    /// An operand read as `t` for the components `comps`, its modifiers applied
    bool load(const Operand& o, const std::vector<uint32_t>& comps, T t, Val& out) {
        Val raw;
        if (!fetch(o, comps, raw)) return false;
        if (o.type == kImm32 && t == T::F16) {   // (a literal made a 16-bit constant here, not converted at run time)
            std::vector<uint32_t> b;
            for (uint32_t i = 0; i < raw.n; i++) b.push_back(o.imm[o.comps == 1 ? 0 : o.swz[comps[i] & 3]]);
            raw = {konst_vec(T::F16, b.data(), raw.n), T::F16, raw.n};
        } else {
            raw = as(raw, t);
        }
        const bool flt = t == T::F32 || t == T::F16;
        if (o.mod & 2) {
            if (flt) raw.id = m_.glsl(type(t, raw.n), GlslFAbs, {raw.id});
            else raw = as({m_.glsl(type(T::I32, raw.n), GlslSAbs, {as(raw, T::I32).id}), T::I32, raw.n}, t);
        }
        if (o.mod & 1) {
            if (flt) raw.id = m_.op(OpFNegate, type(t, raw.n), {raw.id});
            else raw = as({m_.op(OpSNegate, type(T::I32, raw.n), {as(raw, T::I32).id}), T::I32, raw.n}, t);
        }
        out = raw;
        return true;
    }
    static std::vector<uint32_t> bits(uint32_t mask) {
        std::vector<uint32_t> v;
        for (uint32_t i = 0; i < 4; i++)
            if (mask >> i & 1) v.push_back(i);
        return v;
    }
    /// The destination's components from `v` (one value for each of its components, or one for all)
    bool store(const Operand& d, Val v) {
        if (d.type == kNull) return true;
        if (d.type != kTemp) return fail("a destination of type " + std::to_string(d.type));
        if (d.index[0] >= temps_.size()) return fail("a register past dcl_temps");
        const std::vector<uint32_t> comps = bits(d.mask);
        if (v.t == T::Bool) return fail("a boolean kept");
        if (d.half && opt_.half && v.t == T::F32) v = as(v, T::F16);   // (a 16-bit result is rounded to 16 bits)
        v = bits_of(v);
        for (size_t i = 0; i < comps.size(); i++) {
            const Val c = v.n == 1 ? v : extract(v, (uint32_t)i);
            m_.op0(OpStore, {reg_pointer(d.index[0], comps[i]), c.id});
        }
        return true;
    }
    Val saturate(Val v) {
        const uint32_t t = type(v.t, v.n);
        uint32_t zero = 0, one = 0x3f800000;
        return {m_.glsl(t, GlslFClamp, {v.id, splat({konst(v.t, zero), v.t, 1}, v.n).id, splat({konst(v.t, one), v.t, 1}, v.n).id}), v.t, v.n};
    }
    /// The precision a float operation is made at: 16 bits when every float input that is not a literal is 16-bit
    T float_type(const Instruction& in, size_t first_source, size_t sources) {
        if (!opt_.half) return T::F32;
        bool any = false;
        for (size_t i = first_source; i < first_source + sources && i < in.o.size(); i++) {
            const Operand& s = in.o[i];
            if (s.type == kImm32) continue;
            if (!s.half) return T::F32;
            any = true;
        }
        return any || (in.o[0].half) ? T::F16 : T::F32;
    }

    uint32_t builtin(uint32_t which) {
        auto f = builtins_.find(which);
        if (f != builtins_.end()) return f->second;
        const bool flat = which == kThreadInGroupFlat;
        const uint32_t ptr = m_.type_pointer(kInputStorage, flat ? scalar(T::U32) : type(T::U32, 3));
        const uint32_t var = m_.variable(ptr, kInputStorage);
        const uint32_t b = which == kThreadId ? 28u : which == kGroupId ? 26u : which == kThreadInGroup ? 27u : 29u;
        m_.decorate(var, 11, {b});   // (BuiltIn)
        builtins_[which] = var;
        interface_.push_back(var);
        return var;
    }

    void label(uint32_t l) {
        m_.op0(OpLabel, {l});
        block_open_ = true;
    }
    void branch(uint32_t to) {   // (none after a ret: that block has ended)
        if (block_open_) m_.op0(OpBranch, {to});
        block_open_ = false;
    }
    bool fail(const std::string& w) {
        if (why_.empty()) why_ = w;
        return false;
    }

    bool declare(const Instruction& in, Reader& r, uint32_t tok);
    bool alu(const Instruction& in);
    bool translate(const Instruction& in);

    Options opt_;
    Module m_;
    std::string why_;
    bool half_used_ = false;
    std::vector<uint32_t> temps_;                       // (Function variables, uvec4)
    std::map<uint32_t, uint32_t> cbuffers_, samplers_, textures_, uavs_, tgsm_, builtins_;   // (register -> variable)
    std::map<uint32_t, uint32_t> tgsm_stride_;          // (in words)
    uint32_t icb_ = 0;
    std::vector<uint32_t> interface_;
    uint32_t local_[3] = {1, 1, 1};
    uint32_t image_type_ = 0, storage_type_ = 0;
    struct Branch { uint32_t merge, other; bool has_else; };
    std::vector<Branch> branches_;
    bool block_open_ = true;
    uint32_t count_ = 0;
};

bool Translator::declare(const Instruction& in, Reader& r, uint32_t tok) {
    switch (in.op) {
    case kDclGlobalFlags: return true;
    case kDclTemps: {
        const uint32_t n = r.next();
        if (n > 4096) return fail("too many registers");
        temps_.resize(n);
        return true;
    }
    case kDclThreadGroup:
        for (uint32_t& l : local_) l = r.next();
        if (!local_[0] || !local_[1] || !local_[2] || local_[0] > 1024 || local_[1] > 1024 || local_[2] > 64 ||
            local_[0] * local_[1] * local_[2] > 1024)
            return fail("a thread group of an unexpected size");
        return true;
    case kDclInput: {
        Operand o;
        if (!r.operand(o)) return fail("a damaged dcl_input");
        if (o.type != kThreadId && o.type != kGroupId && o.type != kThreadInGroup && o.type != kThreadInGroupFlat)
            return fail("an input of type " + std::to_string(o.type));
        builtin(o.type);
        return true;
    }
    case kDclConstantBuffer: {
        Operand o;
        if (!r.operand(o) || o.type != kCBuffer || o.dims != 2 || o.index[1] > 4096) return fail("a damaged dcl_constant_buffer");
        const uint32_t size = std::max(1u, o.index[1]);
        const uint32_t arr = m_.global(OpTypeArray, {type(T::U32, 4), m_.constant(scalar(T::U32), size)});
        const uint32_t block = m_.id();   // (a struct of its own for each buffer: decorations differ)
        Module::put(m_.globals, OpTypeStruct, {block, arr});
        m_.decorate(arr, 6, {16});        // (ArrayStride)
        m_.decorate(block, 2);            // (Block)
        Module::put(m_.decos, OpMemberDecorate, {block, 0, 35, 0});   // (Offset 0)
        const uint32_t var = m_.variable(m_.type_pointer(kUniformStorage, block), kUniformStorage);
        m_.decorate(var, 34, {0}), m_.decorate(var, 33, {o.index[0]});
        cbuffers_[o.index[0]] = var;
        return true;
    }
    case kDclSampler: {
        Operand o;
        if (!r.operand(o) || o.type != kSampler) return fail("a damaged dcl_sampler");
        const uint32_t var = m_.variable(m_.type_pointer(kUniformConstant, m_.global(OpTypeSampler, {})), kUniformConstant);
        m_.decorate(var, 34, {0}), m_.decorate(var, 33, {100 + o.index[0]});
        samplers_[o.index[0]] = var;
        return true;
    }
    case kDclResource: case kDclUavTyped: {
        Operand o;
        if (!r.operand(o)) return fail("a damaged resource declaration");
        const uint32_t ret = r.next();
        const uint32_t dim = in.controls & 0x1f;
        if (dim != 3) return fail("a resource that is not a 2D texture (dimension " + std::to_string(dim) + ")");
        for (int c = 0; c < 4; c++) {
            const uint32_t k = ret >> (4 * c) & 0xf;
            if (k != 1 && k != 2 && k != 5) return fail("a resource that returns integers");
        }
        const bool uav = in.op == kDclUavTyped;
        if (uav && (in.controls >> 5 & 3)) return fail("a globally coherent or ordered UAV");
        uint32_t& t = uav ? storage_type_ : image_type_;
        if (!t) t = m_.global(OpTypeImage, {scalar(T::F32), 1, 0, 0, 0, uav ? 2u : 1u, 0});   // (2D, sampled 1 / storage 2, Unknown)
        const uint32_t var = m_.variable(m_.type_pointer(kUniformConstant, t), kUniformConstant);
        m_.decorate(var, 34, {0}), m_.decorate(var, 33, {(uav ? 300 : 200) + o.index[0]});
        (uav ? uavs_ : textures_)[o.index[0]] = var;
        return true;
    }
    case kDclTgsmStructured: {
        Operand o;
        if (!r.operand(o) || o.type != kTgsm) return fail("a damaged dcl_tgsm_structured");
        const uint32_t stride = r.next(), count = r.next();
        if (stride % 4 || !count || (uint64_t)stride * count > 65536) return fail("shared memory of an unexpected size");
        const uint32_t words = stride / 4 * count;
        const uint32_t arr = m_.global(OpTypeArray, {scalar(T::U32), m_.constant(scalar(T::U32), words)});
        const uint32_t var = m_.variable(m_.type_pointer(kWorkgroupStorage, arr), kWorkgroupStorage);
        tgsm_[o.index[0]] = var, tgsm_stride_[o.index[0]] = stride / 4;
        return true;
    }
    case kCustomData: {
        if ((tok >> 11) != 3) return fail("custom data that is not an immediate constant buffer");
        const uint32_t len = r.next();
        if (len < 2 || (len - 2) % 4 || len - 2 > r.left()) return fail("a damaged immediate constant buffer");
        std::vector<uint32_t> rows;
        for (uint32_t i = 0; i < (len - 2) / 4; i++) {
            uint32_t b[4];
            for (uint32_t& w : b) w = r.next();
            rows.push_back(konst_vec(T::U32, b, 4));
        }
        if (rows.empty()) return fail("an empty immediate constant buffer");
        const uint32_t arr = m_.global(OpTypeArray, {type(T::U32, 4), m_.constant(scalar(T::U32), (uint32_t)rows.size())});
        const uint32_t init = m_.composite(arr, rows);
        icb_ = m_.variable(m_.type_pointer(kPrivateStorage, arr), kPrivateStorage, init);
        return true;
    }
    default: return fail("the declaration " + std::to_string(in.op));
    }
}

/// The component-wise and the few other arithmetic instructions
bool Translator::alu(const Instruction& in) {
    const Operand& d = in.o[0];
    const std::vector<uint32_t> comps = bits(d.mask);
    const uint32_t n = (uint32_t)comps.size();
    if (!n && d.type != kNull) return fail("a destination with no components");
    std::vector<Val> s(in.o.size());
    const auto src = [&](size_t i, T t) { return load(in.o[i], comps, t, s[i]); };
    const auto result = [&](uint32_t code, T t, std::initializer_list<uint32_t> which) {
        std::vector<uint32_t> w;
        for (uint32_t i : which) w.push_back(s[i].id);
        return Val{m_.op(code, type(t, n), w), t, n};
    };
    const auto glsl = [&](uint32_t which_fn, T t, std::initializer_list<uint32_t> which) {
        std::vector<uint32_t> w;
        for (uint32_t i : which) w.push_back(s[i].id);
        return Val{m_.glsl(type(t, n), which_fn, w), t, n};
    };
    const auto keep = [&](Val v) {
        if (in.saturate) v = saturate(v);
        return store(d, v);
    };
    const auto select = [&](Val cond) {   // (a comparison's true and false: all bits set, or none)
        const uint32_t ones = 0xffffffffu, zero = 0;
        return Val{m_.op(OpSelect, type(T::U32, n), {cond.id, splat({konst(T::U32, ones), T::U32, 1}, n).id, splat({konst(T::U32, zero), T::U32, 1}, n).id}), T::U32, n};
    };
    if (d.type == kNull && in.op != kIMul && in.op != kUDiv) return true;
    switch (in.op) {
    case kAdd: case kMul: case kDiv: case kMin: case kMax: case kMad: {
        const size_t k = in.op == kMad ? 3 : 2;
        const T t = float_type(in, 1, k);
        for (size_t i = 1; i <= k; i++)
            if (!src(i, t)) return false;
        Val v;
        if (in.op == kAdd) v = result(OpFAdd, t, {1, 2});
        if (in.op == kMul) v = result(OpFMul, t, {1, 2});
        if (in.op == kDiv) v = result(OpFDiv, t, {1, 2});
        if (in.op == kMin) v = glsl(GlslFMin, t, {1, 2});
        if (in.op == kMax) v = glsl(GlslFMax, t, {1, 2});
        if (in.op == kMad) {   // (unfused, as Direct3D's mad may be: the multiply rounded first)
            v = result(OpFMul, t, {1, 2});
            v = {m_.op(OpFAdd, type(t, n), {v.id, s[3].id}), t, n};
        }
        return keep(v);
    }
    case kExp: case kLog: case kFrc: case kSqrt: case kRsq: case kRoundNe: case kRoundNi: case kRoundPi: case kRoundZ: case kRcp: {
        const T t = float_type(in, 1, 1);
        if (!src(1, t)) return false;
        if (in.op == kRcp) {
            const Val one = splat({konst(t, 0x3f800000), t, 1}, n);
            return keep({m_.op(OpFDiv, type(t, n), {one.id, s[1].id}), t, n});
        }
        const uint32_t fn = in.op == kExp ? GlslExp2 : in.op == kLog ? GlslLog2 : in.op == kFrc ? GlslFract : in.op == kSqrt ? GlslSqrt
                          : in.op == kRsq ? GlslInverseSqrt : in.op == kRoundNe ? GlslRoundEven : in.op == kRoundNi ? GlslFloor
                          : in.op == kRoundPi ? GlslCeil : GlslTrunc;
        return keep(glsl(fn, t, {1}));
    }
    case kMov: {
        const Operand& a = in.o[1];
        if (!(d.half && opt_.half) && !(a.half && opt_.half && a.type != kImm32) && !in.saturate && !a.mod) {
            if (!src(1, T::U32)) return false;   // (the words as they are)
            return store(d, s[1]);
        }
        const T t = a.type == kImm32 ? (d.half && opt_.half ? T::F16 : T::F32) : float_type(in, 1, 1);
        if (!src(1, t)) return false;
        return keep(s[1]);
    }
    case kMovc: {
        if (!src(1, T::U32)) return false;
        const Val cond{m_.op(OpINotEqual, type(T::Bool, n), {s[1].id, splat({konst(T::U32, 0), T::U32, 1}, n).id}), T::Bool, n};
        const bool flt = (d.half && opt_.half) || in.saturate || in.o[2].mod || in.o[3].mod;
        const T t = flt ? float_type(in, 2, 2) : T::U32;
        if (!src(2, t) || !src(3, t)) return false;
        return keep({m_.op(OpSelect, type(t, n), {cond.id, s[2].id, s[3].id}), t, n});
    }
    case kLt: case kGe: case kEq: case kNe: {
        const T t = float_type(in, 1, 2);
        if (!src(1, t) || !src(2, t)) return false;
        const uint32_t code = in.op == kLt ? OpFOrdLessThan : in.op == kGe ? OpFOrdGreaterThanEqual : in.op == kEq ? OpFOrdEqual : OpFUnordNotEqual;
        return store(d, select(result(code, T::Bool, {1, 2})));
    }
    case kIEq: case kINe: case kILt: case kIGe: case kULt: case kUGe: {
        const T t = in.op == kILt || in.op == kIGe ? T::I32 : T::U32;
        if (!src(1, t) || !src(2, t)) return false;
        const uint32_t code = in.op == kIEq ? OpIEqual : in.op == kINe ? OpINotEqual : in.op == kILt ? OpSLessThan
                            : in.op == kIGe ? OpSGreaterThanEqual : in.op == kULt ? OpULessThan : OpUGreaterThanEqual;
        return store(d, select(result(code, T::Bool, {1, 2})));
    }
    case kIAdd: case kAnd: case kOr: case kXor: case kIMad: case kUMad: case kIMax: case kIMin: case kUMax: case kUMin: {
        const bool sign = in.op == kIMax || in.op == kIMin;
        const T t = sign ? T::I32 : T::U32;
        const size_t k = in.op == kIMad || in.op == kUMad ? 3 : 2;
        for (size_t i = 1; i <= k; i++)
            if (!src(i, t)) return false;
        Val v;
        if (in.op == kIAdd) v = result(OpIAdd, t, {1, 2});
        if (in.op == kAnd) v = result(OpBitwiseAnd, t, {1, 2});
        if (in.op == kOr) v = result(OpBitwiseOr, t, {1, 2});
        if (in.op == kXor) v = result(OpBitwiseXor, t, {1, 2});
        if (in.op == kIMax) v = glsl(GlslSMax, t, {1, 2});
        if (in.op == kIMin) v = glsl(GlslSMin, t, {1, 2});
        if (in.op == kUMax) v = glsl(GlslUMax, t, {1, 2});
        if (in.op == kUMin) v = glsl(GlslUMin, t, {1, 2});
        if (in.op == kIMad || in.op == kUMad) {
            v = result(OpIMul, t, {1, 2});
            v = {m_.op(OpIAdd, type(t, n), {v.id, s[3].id}), t, n};
        }
        return store(d, v);
    }
    case kNot: case kINeg: {
        if (!src(1, in.op == kINeg ? T::I32 : T::U32)) return false;
        return store(d, result(in.op == kINeg ? OpSNegate : OpNot, in.op == kINeg ? T::I32 : T::U32, {1}));
    }
    case kIShl: case kIShr: case kUShr: {
        const T t = in.op == kIShr ? T::I32 : T::U32;
        if (!src(1, t) || !src(2, T::U32)) return false;
        const Val mask = splat({konst(T::U32, 31), T::U32, 1}, n);
        s[2] = {m_.op(OpBitwiseAnd, type(T::U32, n), {s[2].id, mask.id}), T::U32, n};   // (Direct3D takes the low five bits)
        const uint32_t code = in.op == kIShl ? OpShiftLeftLogical : in.op == kIShr ? OpShiftRightArithmetic : OpShiftRightLogical;
        return store(d, result(code, t, {1, 2}));
    }
    case kItoF: case kUtoF: {
        const T from = in.op == kItoF ? T::I32 : T::U32;
        if (!src(1, from)) return false;
        Val v = result(in.op == kItoF ? OpConvertSToF : OpConvertUToF, T::F32, {1});
        return keep(v);
    }
    case kFtoI: case kFtoU: {
        if (!src(1, T::F32)) return false;
        return store(d, result(in.op == kFtoI ? OpConvertFToS : OpConvertFToU, in.op == kFtoI ? T::I32 : T::U32, {1}));
    }
    case kDp2: case kDp3: case kDp4: {
        const uint32_t k = in.op == kDp2 ? 2 : in.op == kDp3 ? 3 : 4;
        std::vector<uint32_t> first;
        for (uint32_t i = 0; i < k; i++) first.push_back(i);
        const T t = float_type(in, 1, 2);
        Val a, b;
        if (!load(in.o[1], first, t, a) || !load(in.o[2], first, t, b)) return false;
        Val v{m_.op(OpDot, scalar(t), {a.id, b.id}), t, 1};
        if (in.saturate) v = saturate(v);
        return store(d, splat(v, n));
    }
    default: return fail("the instruction " + std::to_string(in.op));
    }
}

/// How many operands an instruction has, for those translated here (-1: any other, which the translation refuses)
int operands_of(uint32_t op) {
    switch (op) {
    case kSync: case kElse: case kEndIf: case kRet: return 0;
    case kIf: return 1;
    case kMov: case kExp: case kFrc: case kLog: case kSqrt: case kRsq: case kRoundNe: case kRoundNi: case kRoundPi: case kRoundZ:
    case kRcp: case kFtoI: case kFtoU: case kItoF: case kUtoF: case kNot: case kINeg: return 2;
    case kAdd: case kMul: case kDiv: case kMin: case kMax: case kLt: case kGe: case kEq: case kNe: case kIEq: case kINe: case kILt:
    case kIGe: case kULt: case kUGe: case kIAdd: case kAnd: case kOr: case kXor: case kIShl: case kIShr: case kUShr: case kIMax:
    case kIMin: case kUMax: case kUMin: case kDp2: case kDp3: case kDp4: case kLd: case kResInfo: case kStoreUavTyped: return 3;
    case kMad: case kMovc: case kIMad: case kUMad: case kIMul: case kUDiv: case kUBfe: case kLdStructured: case kStoreStructured: return 4;
    case kSampleL: case kBfi: return 5;
    default: return -1;
    }
}

bool Translator::translate(const Instruction& in) {
    count_++;
    // (a damaged or another shader: its operands are read only where there are as many as the instruction has)
    const int want = operands_of(in.op);
    if (want < 0) return fail("the instruction " + std::to_string(in.op));
    if (in.o.size() != (size_t)want)
        return fail("the instruction " + std::to_string(in.op) + " with " + std::to_string(in.o.size()) + " operands");
    for (size_t i = 0; i < (in.op == kIMul || in.op == kUDiv ? 2u : 1u) && i < in.o.size(); i++)   // (its destinations)
        if (in.op != kIf && in.op != kStoreUavTyped && in.op != kStoreStructured && in.o[i].type == kTemp && !(in.o[i].mask & 0xf))
            return fail("a destination with no components");
    if (!block_open_ && in.op != kElse && in.op != kEndIf) label(m_.id());   // (after a ret: not reached, but in a block all the same)
    const auto image_of = [&](const Operand& o, std::map<uint32_t, uint32_t>& from, uint32_t type_id) -> uint32_t {
        if (o.type != (&from == &uavs_ ? kUav : kResource)) return 0;   // (a texture where a UAV is asked for, or the other way)
        auto f = from.find(o.index[0]);
        if (f == from.end()) return 0;
        return m_.op(OpLoad, type_id, {f->second});
    };
    const auto offsets = [&](std::vector<uint32_t>& w, uint32_t& mask) {
        if (!in.offset[0] && !in.offset[1]) return;
        const uint32_t b[2] = {(uint32_t)in.offset[0], (uint32_t)in.offset[1]};
        mask |= 0x8;   // (ConstOffset)
        w.push_back(konst_vec(T::I32, b, 2));
    };
    switch (in.op) {
    case kSampleL: {   // sample_l dest, coordinates, texture, sampler, level
        const Operand& d = in.o[0];
        const uint32_t img = image_of(in.o[2], textures_, image_type_);
        auto smp = samplers_.find(in.o[3].index[0]);
        if (!img || smp == samplers_.end()) return fail("sample_l from an undeclared texture or sampler");
        Val uv, lod;
        if (!load(in.o[1], {0, 1}, T::F32, uv) || !load(in.o[4], {0}, T::F32, lod)) return false;
        const uint32_t sampler = m_.op(OpLoad, m_.global(OpTypeSampler, {}), {smp->second});
        const uint32_t both = m_.op(OpSampledImage, m_.global(OpTypeSampledImage, {image_type_}), {img, sampler});
        std::vector<uint32_t> w{both, uv.id};
        uint32_t mask = 0x2;   // (Lod)
        std::vector<uint32_t> extra{lod.id};
        offsets(extra, mask);
        w.push_back(mask);
        w.insert(w.end(), extra.begin(), extra.end());
        const Val texel{m_.op(OpImageSampleExplicitLod, type(T::F32, 4), w), T::F32, 4};
        std::vector<uint32_t> pick;
        for (uint32_t c : bits(d.mask)) pick.push_back(in.o[2].swz[c]);
        Val v = shuffle(texel, pick);
        if (in.saturate) v = saturate(v);
        return store(d, v);
    }
    case kLd: {   // ld dest, address (x, y and the level in w), texture
        const Operand& d = in.o[0];
        const uint32_t img = image_of(in.o[2], textures_, image_type_);
        if (!img) return fail("ld from an undeclared texture");
        Val xy, lod;
        if (!load(in.o[1], {0, 1}, T::I32, xy) || !load(in.o[1], {3}, T::I32, lod)) return false;
        std::vector<uint32_t> w{img, xy.id};
        uint32_t mask = 0x2;
        std::vector<uint32_t> extra{lod.id};
        offsets(extra, mask);
        w.push_back(mask);
        w.insert(w.end(), extra.begin(), extra.end());
        const Val texel{m_.op(OpImageFetch, type(T::F32, 4), w), T::F32, 4};
        std::vector<uint32_t> pick;
        for (uint32_t c : bits(d.mask)) pick.push_back(in.o[2].swz[c]);
        return store(d, shuffle(texel, pick));
    }
    case kResInfo: {   // resinfo dest, level, texture: width, height, 0, levels
        const Operand& d = in.o[0];
        const uint32_t kind = in.controls & 3;   // (0 float, 1 1/x, 2 uint)
        const bool uav = in.o[2].type == kUav;   // (a UAV's size: one level, no level asked for)
        const uint32_t img = uav ? image_of(in.o[2], uavs_, storage_type_) : image_of(in.o[2], textures_, image_type_);
        if (!img) return fail("resinfo of an undeclared texture or UAV");
        Val lod;
        if (!load(in.o[1], {0}, T::I32, lod)) return false;
        const Val size = uav ? Val{m_.op(OpImageQuerySize, type(T::I32, 2), {img}), T::I32, 2}
                             : Val{m_.op(OpImageQuerySizeLod, type(T::I32, 2), {img, lod.id}), T::I32, 2};
        const Val levels = uav ? Val{m_.constant(scalar(T::I32), 1), T::I32, 1} : Val{m_.op(OpImageQueryLevels, scalar(T::I32), {img}), T::I32, 1};
        const uint32_t zero = m_.constant(scalar(T::I32), 0);
        Val all{m_.op(OpCompositeConstruct, type(T::I32, 4), {extract(size, 0).id, extract(size, 1).id, zero, levels.id}), T::I32, 4};
        if (kind == 2) {
            all = as(all, T::U32);
        } else {
            all = {m_.op(OpConvertSToF, type(T::F32, 4), {all.id}), T::F32, 4};
            if (kind == 1) {
                const uint32_t one = konst(T::F32, 0x3f800000);
                const Val inv{m_.op(OpFDiv, type(T::F32, 4), {m_.composite(type(T::F32, 4), {one, one, one, one}), all.id}), T::F32, 4};
                all = {m_.op(OpVectorShuffle, type(T::F32, 4), {inv.id, all.id, 0, 1, 2, 7}), T::F32, 4};
            }
        }
        std::vector<uint32_t> pick;
        for (uint32_t c : bits(d.mask)) pick.push_back(in.o[2].swz[c]);
        return store(d, shuffle(all, pick));
    }
    case kStoreUavTyped: {   // store_uav_typed uav, address, value
        auto u = uavs_.find(in.o[0].index[0]);
        if (u == uavs_.end()) return fail("a store to an undeclared UAV");
        Val xy, value;
        if (!load(in.o[1], {0, 1}, T::I32, xy) || !load(in.o[2], {0, 1, 2, 3}, T::F32, value)) return false;
        const uint32_t img = m_.op(OpLoad, storage_type_, {u->second});
        m_.op0(OpImageWrite, {img, xy.id, value.id});
        return true;
    }
    case kLdStructured: case kStoreStructured: {   // (shared memory only: [dest,] element, byte offset, [source,] g#)
        const bool st = in.op == kStoreStructured;
        const Operand& g = st ? in.o[0] : in.o[3];
        auto f = tgsm_.find(g.index[0]);
        if (g.type != kTgsm || f == tgsm_.end()) return fail("a structured buffer that is not shared memory");
        Val element, offset;
        if (!load(in.o[1], {0}, T::U32, element) || !load(in.o[2], {0}, T::U32, offset)) return false;
        const uint32_t u = scalar(T::U32);
        const uint32_t base = m_.op(OpIAdd, u, {m_.op(OpIMul, u, {element.id, m_.constant(u, tgsm_stride_[g.index[0]])}),
                                                 m_.op(OpShiftRightLogical, u, {offset.id, m_.constant(u, 2)})});
        const uint32_t ptr = m_.type_pointer(kWorkgroupStorage, u);
        if (st) {
            const std::vector<uint32_t> comps = bits(g.mask);
            Val v;
            if (!load(in.o[3], comps, T::U32, v)) return false;
            for (size_t i = 0; i < comps.size(); i++) {
                const uint32_t at = m_.op(OpIAdd, u, {base, m_.constant(u, comps[i])});
                m_.op0(OpStore, {m_.op(OpAccessChain, ptr, {f->second, at}), extract(v, (uint32_t)i).id});
            }
            return true;
        }
        const Operand& d = in.o[0];
        std::vector<uint32_t> parts;
        for (uint32_t c : bits(d.mask)) {
            const uint32_t at = m_.op(OpIAdd, u, {base, m_.constant(u, g.swz[c])});
            parts.push_back(m_.op(OpLoad, u, {m_.op(OpAccessChain, ptr, {f->second, at})}));
        }
        const Val v = parts.size() == 1 ? Val{parts[0], T::U32, 1} : Val{m_.op(OpCompositeConstruct, type(T::U32, (uint32_t)parts.size()), parts), T::U32, (uint32_t)parts.size()};
        return store(d, v);
    }
    case kSync: {
        const uint32_t flags = in.controls & 0xf;
        const uint32_t sem = 0x8 | ((flags & 2) ? 0x100u : 0) | ((flags & 0xc) ? 0x800u : 0);   // (AcquireRelease, workgroup / image memory)
        const uint32_t wg = m_.constant(scalar(T::U32), 2), dev = m_.constant(scalar(T::U32), 1);
        const uint32_t scope = (flags & 8) ? dev : wg;
        if (flags & 1) m_.op0(OpControlBarrier, {wg, scope, m_.constant(scalar(T::U32), sem)});
        else m_.op0(OpMemoryBarrier, {scope, m_.constant(scalar(T::U32), sem)});
        return true;
    }
    case kIf: {
        Val c;
        if (!load(in.o[0], {0}, T::U32, c)) return false;
        const bool nz = in.controls >> 7 & 1;   // (bit 18 of the token)
        const uint32_t cond = m_.op(nz ? OpINotEqual : OpIEqual, m_.type_bool(), {c.id, m_.constant(scalar(T::U32), 0)});
        Branch b{m_.id(), m_.id(), false};
        const uint32_t then = m_.id();
        m_.op0(OpSelectionMerge, {b.merge, 0});
        m_.op0(OpBranchConditional, {cond, then, b.other});
        label(then);
        branches_.push_back(b);
        return true;
    }
    case kElse: {
        if (branches_.empty() || branches_.back().has_else) return fail("an else without its if");
        Branch& b = branches_.back();
        branch(b.merge);
        label(b.other);
        b.has_else = true;
        return true;
    }
    case kEndIf: {
        if (branches_.empty()) return fail("an endif without its if");
        const Branch b = branches_.back();
        branches_.pop_back();
        branch(b.merge);
        if (!b.has_else) {
            label(b.other);
            branch(b.merge);
        }
        label(b.merge);
        return true;
    }
    case kRet:
        m_.op0(OpReturn, {});
        block_open_ = false;
        return true;
    case kIMul: {   // imul high, low, a, b
        const Operand& hi = in.o[0];
        const Operand& lo = in.o[1];
        if (hi.type != kNull) return fail("imul's high half");
        if (lo.type == kNull) return true;
        const std::vector<uint32_t> comps = bits(lo.mask);
        Val a, b;
        if (!load(in.o[2], comps, T::U32, a) || !load(in.o[3], comps, T::U32, b)) return false;
        return store(lo, {m_.op(OpIMul, type(T::U32, a.n), {a.id, b.id}), T::U32, a.n});
    }
    case kUDiv: {   // udiv quotient, remainder, a, b; Direct3D: all bits set where b is 0
        for (int which = 0; which < 2; which++) {
            const Operand& d = in.o[which];
            if (d.type == kNull) continue;
            const std::vector<uint32_t> comps = bits(d.mask);
            Val a, b;
            if (!load(in.o[2], comps, T::U32, a) || !load(in.o[3], comps, T::U32, b)) return false;
            const uint32_t n = a.n, t = type(T::U32, n);
            const uint32_t q = m_.op(which ? OpUMod : OpUDiv, t, {a.id, b.id});
            const uint32_t zero = m_.op(OpIEqual, type(T::Bool, n), {b.id, splat({konst(T::U32, 0), T::U32, 1}, n).id});
            store(d, {m_.op(OpSelect, t, {zero, splat({konst(T::U32, 0xffffffffu), T::U32, 1}, n).id, q}), T::U32, n});
        }
        return why_.empty();
    }
    case kUBfe: {   // ubfe dest, width, offset, value
        const Operand& d = in.o[0];
        const std::vector<uint32_t> comps = bits(d.mask);
        Val w, o, v;
        if (!load(in.o[1], comps, T::U32, w) || !load(in.o[2], comps, T::U32, o) || !load(in.o[3], comps, T::U32, v)) return false;
        const uint32_t n = w.n, t = type(T::U32, n), b = type(T::Bool, n);
        const auto c = [&](uint32_t x) { return splat({konst(T::U32, x), T::U32, 1}, n).id; };
        const uint32_t wm = m_.op(OpBitwiseAnd, t, {w.id, c(31)}), om = m_.op(OpBitwiseAnd, t, {o.id, c(31)});
        const uint32_t sum = m_.op(OpIAdd, t, {wm, om});
        // width + offset < 32: (v << (32 - width - offset)) >> (32 - width); else v >> offset; width 0: 0
        const uint32_t left = m_.op(OpShiftLeftLogical, t, {v.id, m_.op(OpISub, t, {c(32), sum})});
        const uint32_t inside = m_.op(OpShiftRightLogical, t, {left, m_.op(OpISub, t, {c(32), wm})});
        const uint32_t past = m_.op(OpShiftRightLogical, t, {v.id, om});
        const uint32_t pick = m_.op(OpSelect, t, {m_.op(OpULessThan, b, {sum, c(32)}), inside, past});
        return store(d, {m_.op(OpSelect, t, {m_.op(OpIEqual, b, {wm, c(0)}), c(0), pick}), T::U32, n});
    }
    case kBfi: {   // bfi dest, width, offset, insert, base
        const Operand& d = in.o[0];
        const std::vector<uint32_t> comps = bits(d.mask);
        Val w, o, ins, base;
        if (!load(in.o[1], comps, T::U32, w) || !load(in.o[2], comps, T::U32, o) || !load(in.o[3], comps, T::U32, ins) ||
            !load(in.o[4], comps, T::U32, base))
            return false;
        const uint32_t n = w.n, t = type(T::U32, n);
        const auto c = [&](uint32_t x) { return splat({konst(T::U32, x), T::U32, 1}, n).id; };
        const uint32_t wm = m_.op(OpBitwiseAnd, t, {w.id, c(31)}), om = m_.op(OpBitwiseAnd, t, {o.id, c(31)});
        const uint32_t mask = m_.op(OpShiftLeftLogical, t, {m_.op(OpISub, t, {m_.op(OpShiftLeftLogical, t, {c(1), wm}), c(1)}), om});
        const uint32_t put = m_.op(OpBitwiseAnd, t, {m_.op(OpShiftLeftLogical, t, {ins.id, om}), mask});
        const uint32_t keep = m_.op(OpBitwiseAnd, t, {base.id, m_.op(OpNot, t, {mask})});
        return store(d, {m_.op(OpBitwiseOr, t, {put, keep}), T::U32, n});
    }
    default: return alu(in);
    }
}

bool Translator::run(const uint32_t* tokens, size_t count, std::vector<uint32_t>& out, std::string& why, Info* info) {
    if (count < 2) return why = "no shader code", false;
    const uint32_t version = tokens[0];
    if ((version >> 16) != 5 || (version >> 4 & 0xf) != 5) return why = "not a shader model 5 compute shader", false;
    const size_t length = tokens[1];
    if (length > count || length < 2) return why = "a damaged shader", false;
    m_.glsl_set = m_.id();
    const uint32_t void_t = m_.type_void(), fn_t = m_.global(OpTypeFunction, {void_t});
    const uint32_t main_id = m_.id();

    Reader r(tokens, length);
    r.seek(2);
    // (declarations come first; the function's own instructions after them, its variables first in its first block)
    std::vector<Instruction> code;
    while (r.at() < length && r.ok()) {
        const size_t start = r.at();
        const uint32_t tok = r.next();
        Instruction in;
        in.op = tok & 0x7ff;
        in.controls = tok >> 11 & 0x1fff;
        in.saturate = tok >> 13 & 1;
        uint32_t len = tok >> 24 & 0x7f;
        if (in.op == kCustomData) {
            if (!declare(in, r, tok)) return why = why_, false;
            continue;
        }
        if (!len) return why = "a damaged instruction", false;
        const bool is_decl = (in.op >= 88 && in.op <= 106) || (in.op >= 143 && in.op <= 162) || in.op == 206;
        if (is_decl) {
            if (in.op == kDclGlobalFlags || in.op == kDclTemps || in.op == kDclThreadGroup || in.op == kDclInput || in.op == kDclConstantBuffer ||
                in.op == kDclSampler || in.op == kDclResource || in.op == kDclUavTyped || in.op == kDclTgsmStructured) {
                if (!declare(in, r, tok)) return why = why_, false;
            } else {
                return why = "the declaration " + std::to_string(in.op), false;
            }
            r.seek(start + len);
            continue;
        }
        if (tok >> 31) {   // (extended opcode tokens: offsets, and the resource's kind, which the declarations give)
            uint32_t ext;
            do {
                ext = r.next();
                if ((ext & 0x3f) == 1) {
                    for (int i = 0; i < 3; i++) {
                        int v = (int)(ext >> (9 + 4 * i) & 0xf);
                        in.offset[i] = v >= 8 ? v - 16 : v;
                    }
                }
            } while (ext >> 31);
        }
        while (r.at() < start + len && r.ok()) {
            Operand o;
            if (!r.operand(o)) return why = "a damaged operand", false;
            in.o.push_back(std::move(o));
        }
        if (!r.ok() || r.at() != start + len) return why = "a damaged instruction", false;
        code.push_back(std::move(in));
    }
    if (!r.ok()) return why = "a damaged shader", false;

    // the function: its registers, then the instructions
    m_.put(m_.body, OpFunction, {void_t, main_id, 0, fn_t});
    m_.op0(OpLabel, {m_.id()});
    const uint32_t reg_ptr = m_.type_pointer(kFunctionStorage, type(T::U32, 4));
    for (uint32_t& t : temps_) t = m_.op(OpVariable, reg_ptr, {kFunctionStorage});
    for (const Instruction& in : code) {
        if (!translate(in)) return why = why_.empty() ? "the instruction " + std::to_string(in.op) : why_, false;
    }
    if (!branches_.empty()) return why = "an if without its endif", false;
    if (block_open_) m_.op0(OpReturn, {});
    m_.op0(OpFunctionEnd, {});

    // the module, in its order
    std::vector<uint32_t> head{0x07230203, 0x00010000, 0x4c53fe06 /* (a generator number of its own) */, 0, 0};
    const auto cap = [&](uint32_t c) { Module::put(head, OpCapability, {c}); };
    cap(1);    // Shader
    cap(50);   // ImageQuery
    cap(56);   // StorageImageWriteWithoutFormat
    if (half_used_) cap(9);   // Float16
    {
        std::vector<uint32_t> w{m_.glsl_set};
        put_string(w, "GLSL.std.450");
        Module::put(head, OpExtInstImport, w);
    }
    Module::put(head, OpMemoryModel, {0, 1});
    {
        std::vector<uint32_t> w{5, main_id};
        put_string(w, "main");
        w.insert(w.end(), interface_.begin(), interface_.end());
        Module::put(head, OpEntryPoint, w);
    }
    Module::put(head, OpExecutionMode, {main_id, 17, local_[0], local_[1], local_[2]});
    out = head;
    out.insert(out.end(), m_.decos.begin(), m_.decos.end());
    out.insert(out.end(), m_.globals.begin(), m_.globals.end());
    out.insert(out.end(), m_.body.begin(), m_.body.end());
    out[3] = m_.bound;
    if (info) {
        for (int i = 0; i < 3; i++) info->local[i] = local_[i];
        info->instructions = count_, info->uses_half = half_used_;
        const auto keys = [](const std::map<uint32_t, uint32_t>& m) {
            std::vector<uint32_t> v;
            for (const auto& [k, var] : m) v.push_back(k);
            return v;
        };
        info->constants = keys(cbuffers_), info->samplers = keys(samplers_), info->textures = keys(textures_), info->uavs = keys(uavs_);
    }
    return true;
}

} // namespace

bool translate(const uint8_t* data, size_t size, std::vector<uint32_t>& spirv, std::string& why, const Options& options, Info* info) {
    // the container: "DXBC", a checksum, 1, its size, the chunks' count and offsets; SHEX (or SHDR) holds the program
    const auto u32 = [&](size_t at) { uint32_t v = 0; if (at + 4 <= size) std::memcpy(&v, data + at, 4); return v; };
    if (size < 32 || std::memcmp(data, "DXBC", 4) != 0) return why = "not Direct3D bytecode", false;
    if (u32(24) != size) return why = "a damaged container", false;
    const uint32_t chunks = u32(28);
    if (chunks > 64 || 32 + chunks * 4ull > size) return why = "a damaged container", false;
    for (uint32_t i = 0; i < chunks; i++) {
        const uint32_t at = u32(32 + 4 * i);
        if ((uint64_t)at + 8 > size) return why = "a damaged container", false;
        const uint32_t bytes = u32(at + 4);
        if ((uint64_t)at + 8 + bytes > size || bytes % 4) return why = "a damaged container", false;
        if (std::memcmp(data + at, "SHEX", 4) == 0 || std::memcmp(data + at, "SHDR", 4) == 0) {
            std::vector<uint32_t> tokens(bytes / 4);
            std::memcpy(tokens.data(), data + at + 8, bytes);
            Translator t(options);
            return t.run(tokens.data(), tokens.size(), spirv, why, info);
        }
    }
    return why = "no shader program in the container", false;
}

} // namespace dxbc_spirv


extern "C" int dxbc_spirv_translate_c(const uint8_t* dxbc, size_t size, int half_fp16,
                                      void** out_spv, size_t* out_size,
                                      char* err_buf, size_t err_size) {
    if (out_spv) *out_spv = nullptr;
    if (out_size) *out_size = 0;
    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!dxbc || size == 0 || !out_spv || !out_size) {
        if (err_buf && err_size > 0) std::snprintf(err_buf, err_size, "invalid argument");
        return -1;
    }
    dxbc_spirv::Options opt;
    opt.half = (half_fp16 != 0);
    std::vector<uint32_t> spv;
    std::string why;
    if (!dxbc_spirv::translate(dxbc, size, spv, why, opt, nullptr) || spv.empty()) {
        if (err_buf && err_size > 0) {
            std::snprintf(err_buf, err_size, "%s", why.empty() ? "translation refused" : why.c_str());
        }
        return -2;
    }
    const size_t bytes = spv.size() * sizeof(uint32_t);
    void* buf = std::malloc(bytes);
    if (!buf) {
        if (err_buf && err_size > 0) std::snprintf(err_buf, err_size, "out of memory (%zu bytes)", bytes);
        return -3;
    }
    std::memcpy(buf, spv.data(), bytes);
    *out_spv = buf;
    *out_size = bytes;
    return 0;
}

extern "C" void dxbc_spirv_free_c(void* spv) {
    std::free(spv);
}
