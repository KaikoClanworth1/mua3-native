// Compiles the shader translator's HLSL dialect to SPIR-V (Vulkan), with the front end of hlsl.cpp (lexer, parser)
// and a code generator of its own. No optimisation: the driver's compiler does that. As with the DXBC generator,
// anything outside the dialect fails with an error.
//
// What the Vulkan renderer has to match (gpu/dxbc/spirv.h has the constants):
//   - one descriptor set per stage (vertex 0, pixel 1; compute 0), bindings by Direct3D register:
//     cbuffer bN -> uniform block at N; texture / buffer tN -> kTextureBase + N; sampler sN -> kSamplerBase + N;
//     RW buffer uN -> kUavBase + N. Textures and samplers are separate objects, as in Direct3D.
//   - ByteAddressBuffer / RWByteAddressBuffer are storage buffers of 32-bit words.
//   - vertex inputs and varyings ATTRn are location n; pixel outputs SV_Targetn are location n.
//   - clip space is Direct3D's: draw with a viewport of negative height.
//   - SV_InstanceID is the instance index: draw with first instance 0 (the shader adds the base it is given).
#define MUA3_HLSL_FRONT_END_ONLY
#include "gpu/dxbc/hlsl.cpp"

#include "gpu/dxbc/spirv.h"

namespace gpu::dxbc {
namespace {

namespace spv {
enum : u32 {
    OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14, OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
    OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25,
    OpTypeSampler = 26, OpTypeSampledImage = 27, OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30,
    OpTypePointer = 32, OpTypeFunction = 33, OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43,
    OpConstantComposite = 44, OpFunction = 54, OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61,
    OpStore = 62, OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72, OpVectorExtractDynamic = 77,
    OpVectorShuffle = 79, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpCompositeInsert = 82, OpSampledImage = 86,
    OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88, OpImageSampleDrefImplicitLod = 89,
    OpImageSampleDrefExplicitLod = 90, OpImageFetch = 95, OpImageGather = 96, OpImageDrefGather = 97, OpImage = 100,
    OpImageQuerySizeLod = 103, OpImageQuerySize = 104, OpImageQueryLod = 105, OpImageQueryLevels = 106,
    OpConvertFToU = 109, OpConvertFToS = 110, OpConvertSToF = 111, OpConvertUToF = 112, OpBitcast = 124, OpSNegate = 126,
    OpFNegate = 127, OpIAdd = 128, OpFAdd = 129, OpISub = 130, OpFSub = 131, OpIMul = 132, OpFMul = 133, OpUDiv = 134,
    OpFDiv = 136, OpUMod = 137, OpUMulExtended = 151, OpSMulExtended = 152, OpIsNan = 156, OpIsInf = 157, OpLogicalNotEqual = 165, OpLogicalOr = 166,
    OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169, OpIEqual = 170, OpINotEqual = 171, OpUGreaterThan = 172,
    OpSGreaterThan = 173, OpUGreaterThanEqual = 174, OpSGreaterThanEqual = 175, OpULessThan = 176, OpSLessThan = 177,
    OpULessThanEqual = 178, OpSLessThanEqual = 179, OpFOrdEqual = 180, OpFUnordNotEqual = 183, OpFOrdLessThan = 184,
    OpFOrdGreaterThan = 186, OpFOrdLessThanEqual = 188, OpFOrdGreaterThanEqual = 190, OpShiftRightLogical = 194,
    OpShiftRightArithmetic = 195, OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199,
    OpNot = 200, OpBitReverse = 204, OpBitCount = 205, OpControlBarrier = 224, OpMemoryBarrier = 225, OpAtomicExchange = 229,
    OpAtomicIAdd = 234, OpAtomicUMin = 237, OpAtomicUMax = 239, OpAtomicAnd = 240, OpAtomicOr = 241, OpAtomicXor = 242,
    OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249, OpBranchConditional = 250, OpSwitch = 251,
    OpKill = 252, OpReturn = 253, OpUnreachable = 255,
};
enum : u32 { // GLSL.std.450
    Round = 1, RoundEven = 2, Trunc = 3, FAbs = 4, SAbs = 5, Floor = 8, Ceil = 9, Fract = 10, Sin = 13, Cos = 14, Exp2 = 29,
    Log2 = 30, Sqrt = 31, InverseSqrt = 32, UMin = 38, SMin = 39, UMax = 41, SMax = 42, PackHalf2x16 = 58,
    UnpackHalf2x16 = 62, FindILsb = 73, FindUMsb = 75, NMin = 79, NMax = 80,
};
enum : u32 { // storage classes
    UniformConstant = 0, Input = 1, Uniform = 2, Output = 3, Workgroup = 4, Private = 6, Function = 7, StorageBuffer = 12,
};
enum : u32 { // decorations
    Block = 2, ArrayStride = 6, BuiltIn = 11, NoPerspective = 13, Flat = 14, NonWritable = 24, Location = 30, Binding = 33,
    DescriptorSet = 34, Offset = 35, NoContraction = 42,
};
enum : u32 { // built-ins
    Position = 0, FragCoord = 15, FrontFacing = 17, FragDepth = 22, WorkgroupId = 26, LocalInvocationId = 27,
    GlobalInvocationId = 28, LocalInvocationIndex = 29, VertexIndex = 42, InstanceIndex = 43,
};
} // namespace spv

struct V { // a value: an id of type t; literals also carry their bits (constant folding of indices)
    u32 id = 0;
    Ty t;
    bool konst = false;
    u32 bits = 0;
};

class SpirvGen {
public:
    SpirvGen(Parser& p, Stage stage, bool float64) : p_(p), stage_(stage), float64_(float64) {}
    std::vector<SpirvBinding> bindings; // filled by Run

    std::vector<u32> Run() {
        auto mit = p_.funcs.find("main");
        if (mit == p_.funcs.end())
            Fail("no main");
        const Func& main = mit->second;
        glsl_ = NewId();
        for (auto& [name, f] : p_.funcs) // textures sampled with a depth comparison are declared as depth images
            FindShadowTextures(f.body.get());
        // Globals.
        for (auto& [name, g] : p_.globals) {
            Var v;
            v.t = g.t;
            v.array = g.array;
            if (g.groupshared) {
                if (g.t.b != B::Uint || g.t.n != 1 || !g.array)
                    Fail("groupshared " + name + ": only uint arrays");
                v.sc = spv::Workgroup;
            } else {
                v.sc = spv::Private;
            }
            v.id = GlobalVar(VarType(v), v.sc);
            globals_[name] = v;
        }
        // The entry point.
        const u32 fn_void = FnVoidType();
        main_id_ = NewId();
        BeginFunction(main_id_, fn_void);
        scopes_.emplace_back();
        for (auto& prm : main.params)
            DeclareMainParam(prm);
        for (auto& [name, g] : p_.globals) { // static initialisers (zero by default, as HLSL statics are)
            const Var& v = globals_[name];
            if (v.array || v.sc != spv::Private)
                continue;
            Store(v, g.init ? Convert(Eval(g.init.get()), v.t) : Zero(v.t));
        }
        in_main_ = true;
        main_ret_struct_ = main.ret_struct;
        if (stage_ != Stage::Compute && main.ret_struct.empty())
            Fail("entry point without an output struct");
        CompileStmt(main.body.get());
        if (!terminated_) {
            WriteOutputs();
            Emit(spv::OpReturn, {});
        }
        in_main_ = false;
        scopes_.pop_back();
        EndFunction();
        while (!queue_.empty()) { // user functions, as they are discovered
            FuncInfo* fi = queue_.back();
            queue_.pop_back();
            cur_fn_ = fi;
            // ("KPart" functions are a big kernel cut into pieces for a driver's compiler: kept apart)
            BeginFunction(fi->id, fn_void, fi->f->name.rfind("KPart", 0) == 0 ? 2u /* DontInline */ : 0u);
            scopes_.emplace_back();
            for (size_t i = 0; i < fi->f->params.size(); i++)
                scopes_.back()[fi->f->params[i].name] = fi->params[i];
            CompileStmt(fi->f->body.get());
            if (!terminated_)
                Emit(spv::OpReturn, {});
            scopes_.pop_back();
            EndFunction();
            cur_fn_ = nullptr;
        }
        return Assemble(main);
    }

private:
    struct Var {
        u32 id = 0;
        Ty t;
        u32 array = 0;
        u32 sc = spv::Function;
        bool konst = false; // an unrolled loop's counter
        V value;
        bool frag_coord = false; // SV_Position in a pixel shader: w is 1/w there
    };
    struct FuncInfo {
        const Func* f = nullptr;
        u32 id = 0;
        std::vector<Var> params;
        Var ret;
        bool queued = false;
    };

    Parser& p_;
    Stage stage_;
    // The GPU has 64-bit floats. Without them the few programs with double arithmetic compute in 32-bit floats: a
    // double there is a float, and asdouble / asuint convert between the 64-bit pattern and it (less precise).
    bool float64_ = true;
    static bool IsF(B b) { return b == B::Float || b == B::Double; }
    u32 next_id_ = 1;
    u32 glsl_ = 0, main_id_ = 0;
    std::vector<u32> decor_, types_, funcs_, body_, locals_;
    std::vector<u32> interface_;
    std::map<std::string, Var> globals_;
    std::vector<std::map<std::string, Var>> scopes_;
    std::map<std::string, FuncInfo> fn_;
    std::vector<FuncInfo*> queue_;
    FuncInfo* cur_fn_ = nullptr;
    bool in_main_ = false, terminated_ = false;
    std::string main_ret_struct_;
    std::vector<StructMember> out_members_;
    std::vector<Var> out_vars_;      // the output struct's members as locals
    std::vector<u32> out_targets_;   // the output variables they are copied to
    bool depth_out_ = false, uses_kill_ = false;
    std::set<u32> caps_;

    std::set<std::string> shadow_textures_;
    void FindShadowTextures(const Expr* e) {
        if (!e)
            return;
        if (e->k == Expr::Method && !e->a.empty() && e->a[0]->k == Expr::Name &&
            (e->op == "SampleCmp" || e->op == "SampleCmpLevelZero" || e->op == "GatherCmp"))
            shadow_textures_.insert(e->a[0]->op);
        for (auto& a : e->a)
            FindShadowTextures(a.get());
    }
    void FindShadowTextures(const Stmt* st) {
        if (!st)
            return;
        FindShadowTextures(st->e.get());
        FindShadowTextures(st->inc.get());
        for (auto& d : st->decls)
            FindShadowTextures(d.init.get());
        for (auto& b : st->body)
            FindShadowTextures(b.get());
        for (auto& c : st->cases)
            for (auto& b : c.second)
                FindShadowTextures(b.get());
    }

    u32 NewId() { return next_id_++; }
    static void Put(std::vector<u32>& w, u32 op, std::initializer_list<u32> ops) {
        w.push_back(op | (u32(ops.size() + 1) << 16));
        w.insert(w.end(), ops);
    }
    static void PutV(std::vector<u32>& w, u32 op, const std::vector<u32>& ops) {
        w.push_back(op | (u32(ops.size() + 1) << 16));
        w.insert(w.end(), ops.begin(), ops.end());
    }
    void Emit(u32 op, std::initializer_list<u32> ops) {
        Put(body_, op, ops);
        terminated_ = op == spv::OpReturn || op == spv::OpKill || op == spv::OpBranch || op == spv::OpBranchConditional ||
                      op == spv::OpSwitch || op == spv::OpUnreachable;
    }
    void Label(u32 id) {
        Put(body_, spv::OpLabel, {id});
        terminated_ = false;
    }
    // Code after a return / break / continue / discard: a block nothing reaches, so it stays valid.
    void EnsureOpen() {
        if (terminated_)
            Label(NewId());
    }
    void Decorate(u32 id, u32 d, std::initializer_list<u32> args = {}) {
        std::vector<u32> o{id, d};
        o.insert(o.end(), args);
        PutV(decor_, spv::OpDecorate, o);
    }

    // ---------------- types and constants (each made once)
    std::map<std::vector<u32>, u32> type_cache_;
    u32 Type(u32 op, std::vector<u32> ops) {
        std::vector<u32> key{op};
        key.insert(key.end(), ops.begin(), ops.end());
        auto [it, fresh] = type_cache_.try_emplace(key, 0);
        if (fresh) {
            it->second = NewId();
            std::vector<u32> o{it->second};
            o.insert(o.end(), ops.begin(), ops.end());
            if (op == spv::OpConstant || op == spv::OpConstantTrue || op == spv::OpConstantFalse)
                std::swap(o[0], o[1]); // (constants: result type, then the id)
            PutV(types_, op, o);
        }
        return it->second;
    }
    u32 VoidType() { return Type(spv::OpTypeVoid, {}); }
    u32 FnVoidType() { return Type(spv::OpTypeFunction, {VoidType()}); }
    u32 Scalar(B b) {
        switch (b) {
        case B::Bool: return Type(spv::OpTypeBool, {});
        case B::Int: return Type(spv::OpTypeInt, {32, 1});
        case B::Uint: return Type(spv::OpTypeInt, {32, 0});
        case B::Float: return Type(spv::OpTypeFloat, {32});
        case B::Double:
            if (!float64_)
                return Type(spv::OpTypeFloat, {32});
            caps_.insert(10); // Float64
            return Type(spv::OpTypeFloat, {64});
        default: Fail("void value");
        }
    }
    u32 T(Ty t) { return t.n <= 1 ? Scalar(t.b) : Type(spv::OpTypeVector, {Scalar(t.b), t.n}); }
    u32 Ptr(u32 type, u32 sc) { return Type(spv::OpTypePointer, {sc, type}); }
    u32 ArrayType(u32 elem, u32 count) { return Type(spv::OpTypeArray, {elem, ConstU(count).id}); }
    u32 VarType(const Var& v) { return v.array ? ArrayType(T(v.t), v.array) : T(v.t); }
    u32 GlobalVar(u32 type, u32 sc) {
        const u32 id = NewId();
        Put(types_, spv::OpVariable, {Ptr(type, sc), id, sc});
        if (sc == spv::Input || sc == spv::Output)
            interface_.push_back(id);
        return id;
    }
    u32 LocalVar(u32 type) {
        const u32 id = NewId();
        Put(locals_, spv::OpVariable, {Ptr(type, spv::Function), id, spv::Function});
        return id;
    }
    V Const(B b, u32 bits) {
        V v;
        v.t = {b, 1};
        v.konst = true;
        v.bits = bits;
        if (b == B::Bool) {
            v.bits = bits ? ~0u : 0u;
            v.id = Type(bits ? spv::OpConstantTrue : spv::OpConstantFalse, {Scalar(B::Bool)});
        } else if (b == B::Double) { // (only zero: other double values come from conversions at run time)
            if (bits)
                Fail("double constant");
            v.konst = false;
            v.id = float64_ ? Type(spv::OpConstant, {Scalar(b), 0, 0}) : Type(spv::OpConstant, {Scalar(b), 0});
        } else {
            v.id = Type(spv::OpConstant, {Scalar(b), bits});
        }
        return v;
    }
    V ConstU(u32 x) { return Const(B::Uint, x); }
    V ConstI(s32 x) { return Const(B::Int, u32(x)); }
    V ConstF(float f) {
        u32 b;
        std::memcpy(&b, &f, 4);
        return Const(B::Float, b);
    }
    V Zero(Ty t) { return Convert(Const(t.b, 0), t); }

    // ---------------- instructions with a result
    V Op(u32 op, Ty t, std::initializer_list<u32> ops) {
        EnsureOpen();
        V r;
        r.t = t;
        r.id = NewId();
        std::vector<u32> o{T(t), r.id};
        o.insert(o.end(), ops);
        PutV(body_, op, o);
        return r;
    }
    V Ext(u32 inst, Ty t, std::initializer_list<u32> ops) {
        EnsureOpen();
        V r;
        r.t = t;
        r.id = NewId();
        std::vector<u32> o{T(t), r.id, glsl_, inst};
        o.insert(o.end(), ops);
        PutV(body_, spv::OpExtInst, o);
        return r;
    }
    // Float arithmetic exactly as written (no fused multiply-add): passes that draw the same geometry with different
    // shaders must compute the same positions.
    V Arith(u32 op, Ty t, u32 a, u32 b) {
        V r = Op(op, t, {a, b});
        Decorate(r.id, spv::NoContraction);
        return r;
    }

    // ---------------- conversions
    V Splat(V v, u8 n) {
        if (v.t.n == n)
            return v;
        if (v.t.n != 1)
            Fail("cannot widen vector");
        EnsureOpen();
        V r;
        r.t = {v.t.b, n};
        r.id = NewId();
        std::vector<u32> o{T(r.t), r.id};
        for (u8 i = 0; i < n; i++)
            o.push_back(v.id);
        PutV(body_, spv::OpCompositeConstruct, o);
        return r;
    }
    V Swizzle(V v, const u8* comps, int n) {
        if (v.t.n == 1) { // a scalar's .x / .xxxx
            return n == 1 ? v : Splat(v, u8(n));
        }
        if (n == 1) {
            V r = Op(spv::OpCompositeExtract, {v.t.b, 1}, {v.id, comps[0]});
            return r;
        }
        EnsureOpen();
        V r;
        r.t = {v.t.b, u8(n)};
        r.id = NewId();
        std::vector<u32> o{T(r.t), r.id, v.id, v.id};
        for (int i = 0; i < n; i++)
            o.push_back(comps[i]);
        PutV(body_, spv::OpVectorShuffle, o);
        return r;
    }
    V Convert(V v, Ty to) {
        if (to.b == B::Void)
            return v;
        if (v.t.n != to.n) {
            if (v.t.n == 1) {
                // (the base first, so a literal stays one)
                v = Convert(v, {to.b, 1});
                return Splat(v, to.n);
            }
            if (v.t.n < to.n)
                Fail("cannot widen vector");
            static const u8 id4[4] = {0, 1, 2, 3};
            v = Swizzle(v, id4, to.n);
        }
        if (v.t.b == to.b)
            return v;
        const Ty t{to.b, to.n};
        const B from = v.t.b;
        if (to.b == B::Double || from == B::Double) { // doubles: always at run time
            if (IsF(to.b) && IsF(from)) {
                if (!float64_) { // (the same 32-bit type under both names)
                    v.t.b = to.b;
                    v.konst = false;
                    return v;
                }
                return Op(115 /* OpFConvert */, t, {v.id});
            }
            if (to.b == B::Double) {
                if (from == B::Bool)
                    return Convert(Convert(v, {B::Float, v.t.n}), t);
                return Op(from == B::Int ? spv::OpConvertSToF : spv::OpConvertUToF, t, {v.id});
            }
            if (to.b == B::Bool)
                return Op(spv::OpFUnordNotEqual, t, {v.id, Zero(v.t).id});
            return Op(to.b == B::Int ? spv::OpConvertFToS : spv::OpConvertFToU, t, {v.id});
        }
        if (v.konst && to.n == 1) { // literals convert at compile time
            const u32 x = v.bits;
            float f;
            std::memcpy(&f, &x, 4);
            if (to.b == B::Bool)
                return Const(B::Bool, from == B::Float ? f != 0.0f : x != 0);
            if (to.b == B::Float)
                return ConstF(from == B::Int ? float(s32(x)) : from == B::Uint ? float(x) : (x ? 1.0f : 0.0f));
            if (from == B::Float)
                return Const(to.b, to.b == B::Int ? u32(s32(f)) : u32(f < 0 ? 0 : f));
            return Const(to.b, from == B::Bool ? (x ? 1u : 0u) : x);
        }
        auto is_int = [](B b) { return b == B::Int || b == B::Uint; };
        if (is_int(from) && is_int(to.b))
            return Op(spv::OpBitcast, t, {v.id});
        switch (to.b) {
        case B::Bool:
            if (from == B::Float)
                return Op(spv::OpFUnordNotEqual, t, {v.id, Zero(v.t).id});
            return Op(spv::OpINotEqual, t, {v.id, Zero(v.t).id});
        case B::Float:
            if (from == B::Bool)
                return Op(spv::OpSelect, t, {v.id, Splat(ConstF(1.0f), t.n).id, Splat(ConstF(0.0f), t.n).id});
            return Op(from == B::Int ? spv::OpConvertSToF : spv::OpConvertUToF, t, {v.id});
        case B::Int:
        case B::Uint:
            if (from == B::Bool)
                return Op(spv::OpSelect, t, {v.id, Splat(Const(to.b, 1), t.n).id, Splat(Const(to.b, 0), t.n).id});
            return Op(to.b == B::Int ? spv::OpConvertFToS : spv::OpConvertFToU, t, {v.id});
        default:
            Fail("bad conversion");
        }
    }
    // The same bits as another type (Direct3D registers are typeless; asfloat / asuint / asint).
    V Bits(V v, B to) {
        if (v.t.b == to)
            return v;
        if (v.t.b == B::Bool) { // true is all ones
            V u = Op(spv::OpSelect, {B::Uint, v.t.n}, {v.id, Splat(ConstU(~0u), v.t.n).id, Splat(ConstU(0), v.t.n).id});
            return to == B::Uint ? u : Op(spv::OpBitcast, {to, v.t.n}, {u.id});
        }
        if (v.konst && v.t.n == 1 && to != B::Bool)
            return Const(to, v.bits);
        if (to == B::Bool)
            return Convert(v, {B::Bool, v.t.n});
        return Op(spv::OpBitcast, {to, v.t.n}, {v.id});
    }
    static B Promote(B a, B b) {
        if (a == B::Double || b == B::Double)
            return B::Double;
        if (a == B::Float || b == B::Float)
            return B::Float;
        if (a == B::Uint || b == B::Uint)
            return B::Uint;
        return B::Int;
    }

    // ---------------- variables
    const Var* Lookup(const std::string& n) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
            if (auto f = it->find(n); f != it->end())
                return &f->second;
        if (auto g = globals_.find(n); g != globals_.end())
            return &g->second;
        return nullptr;
    }
    V Read(const Var& v) {
        if (v.konst)
            return v.value;
        V r = Op(spv::OpLoad, v.t, {v.id});
        if (v.frag_coord) { // Direct3D's SV_Position.w is w, Vulkan's FragCoord.w is 1/w
            V w = Op(spv::OpCompositeExtract, {B::Float, 1}, {r.id, 3});
            w = Op(spv::OpFDiv, {B::Float, 1}, {ConstF(1.0f).id, w.id});
            r = Op(spv::OpCompositeInsert, r.t, {w.id, r.id, 3});
        }
        return r;
    }
    void Store(const Var& v, V val) {
        if (v.konst || v.sc == spv::Input)
            Fail("assignment to a constant or an input");
        EnsureOpen();
        Put(body_, spv::OpStore, {v.id, val.id});
    }
    u32 ElementPtr(const Var& v, V index) {
        EnsureOpen();
        const u32 id = NewId();
        Put(body_, spv::OpAccessChain, {Ptr(T(v.t), v.sc), id, v.id, index.id});
        return id;
    }

    struct LValue {
        enum K { Whole, Comps, Element } k = Whole;
        const Var* var = nullptr;
        std::vector<u8> comps;
        V index;
        Ty t;
    };
    static bool IsSwizzle(const std::string& m) {
        if (m.empty() || m.size() > 4)
            return false;
        for (char c : m)
            if (!std::strchr("xyzwrgba", c))
                return false;
        return true;
    }
    static u8 CompOf(char c) {
        switch (c) {
        case 'x': case 'r': return 0;
        case 'y': case 'g': return 1;
        case 'z': case 'b': return 2;
        default: return 3;
        }
    }
    const Var* MemberVar(const Expr* e) {
        if (e->k != Expr::Member || e->a[0]->k != Expr::Name)
            return nullptr;
        return Lookup(e->a[0]->op + "." + e->op);
    }
    LValue EvalLValue(const Expr* e) {
        LValue lv;
        if (const Var* mv = MemberVar(e)) {
            lv.var = mv;
            lv.t = mv->t;
            return lv;
        }
        if (e->k == Expr::Name) {
            const Var* v = Lookup(e->op);
            if (!v)
                Fail("unknown variable " + e->op);
            lv.var = v;
            lv.t = v->t;
            return lv;
        }
        if (e->k == Expr::Member && IsSwizzle(e->op)) {
            LValue base = EvalLValue(e->a[0].get());
            if (base.k != LValue::Whole)
                Fail("unsupported swizzle target");
            base.k = LValue::Comps;
            for (char c : e->op)
                base.comps.push_back(CompOf(c));
            base.t.n = u8(e->op.size());
            return base;
        }
        if (e->k == Expr::Index && e->a[0]->k == Expr::Name) {
            const Var* v = Lookup(e->a[0]->op);
            if (!v)
                Fail("unknown array " + e->a[0]->op);
            if (v->array) {
                lv.k = LValue::Element;
                lv.var = v;
                lv.t = v->t;
                lv.index = Convert(Eval(e->a[1].get()), {B::Uint, 1});
                return lv;
            }
            if (v->t.n > 1) { // a vector's element, with a constant index
                V i = Eval(e->a[1].get());
                if (!i.konst)
                    Fail("dynamic vector element write");
                lv.k = LValue::Comps;
                lv.var = v;
                lv.comps = {u8(i.bits)};
                lv.t = {v->t.b, 1};
                return lv;
            }
        }
        Fail("unsupported assignment target");
    }
    V ReadLValue(const LValue& lv) {
        if (lv.k == LValue::Element)
            return Op(spv::OpLoad, lv.t, {ElementPtr(*lv.var, lv.index)});
        V v = Read(*lv.var);
        return lv.k == LValue::Comps ? Swizzle(v, lv.comps.data(), int(lv.comps.size())) : v;
    }
    void WriteLValue(const LValue& lv, V v) {
        v = Convert(v, lv.t);
        if (lv.k == LValue::Element) {
            const u32 ptr = ElementPtr(*lv.var, lv.index);
            Put(body_, spv::OpStore, {ptr, v.id});
            return;
        }
        if (lv.k == LValue::Whole) {
            Store(*lv.var, v);
            return;
        }
        if (lv.var->t.n == 1) { // "x.x = ..." on a scalar
            Store(*lv.var, v);
            return;
        }
        V whole = Op(spv::OpLoad, lv.var->t, {lv.var->id});
        for (size_t i = 0; i < lv.comps.size(); i++) {
            V c = v.t.n == 1 ? v : Op(spv::OpCompositeExtract, {v.t.b, 1}, {v.id, u32(i)});
            whole = Op(spv::OpCompositeInsert, whole.t, {c.id, whole.id, lv.comps[i]});
        }
        Store(*lv.var, whole);
    }

    // ---------------- cbuffers and other resources
    struct ResVar {
        u32 id = 0, type = 0;
    };
    std::map<u32, ResVar> cbs_;
    std::map<std::string, ResVar> res_;
    u32 Set() const { return stage_ == Stage::Pixel ? 1 : 0; }
    const ResVar& Cb(u32 slot) {
        auto [it, fresh] = cbs_.try_emplace(slot);
        if (fresh) {
            auto sz = p_.cb_size.find(slot);
            const u32 rows = sz == p_.cb_size.end() ? 1 : std::max<u32>(sz->second, 1);
            const u32 vec = T({B::Uint, 4});
            const u32 arr = NewId(); // (not shared with other arrays: it carries the stride)
            Put(types_, spv::OpTypeArray, {arr, vec, ConstU(rows).id});
            Decorate(arr, spv::ArrayStride, {16});
            const u32 st = NewId();
            Put(types_, spv::OpTypeStruct, {st, arr});
            Decorate(st, spv::Block);
            PutV(decor_, spv::OpMemberDecorate, {st, 0, spv::Offset, 0});
            it->second.type = st;
            it->second.id = GlobalVar(st, spv::Uniform);
            Decorate(it->second.id, spv::DescriptorSet, {Set()});
            Decorate(it->second.id, spv::Binding, {slot});
            bindings.push_back({SpirvBinding::UniformBuffer, slot, slot});
        }
        return it->second;
    }
    // Row `row` (+ a run-time index) of cbuffer `slot`, as the field's type.
    V CbRead(const CBField& f, const V* index) {
        const ResVar& cb = Cb(f.slot);
        V row = ConstU(f.row);
        if (index)
            row = index->konst ? ConstU(f.row + index->bits) : Op(spv::OpIAdd, {B::Uint, 1}, {row.id, index->id});
        EnsureOpen();
        const u32 ptr = NewId();
        Put(body_, spv::OpAccessChain, {Ptr(T({B::Uint, 4}), spv::Uniform), ptr, cb.id, ConstU(0).id, row.id});
        V v = Op(spv::OpLoad, {B::Uint, 4}, {ptr});
        if (f.t.b != B::Uint)
            v = Bits(v, f.t.b);
        static const u8 id4[4] = {0, 1, 2, 3};
        return f.t.n < 4 ? Swizzle(v, id4, f.t.n) : v;
    }
    const Resource& Res(const std::string& n) {
        auto it = p_.resources.find(n);
        if (it == p_.resources.end())
            Fail("unknown resource " + n);
        return it->second;
    }
    u32 ImageType(const Resource& r, bool shadow) {
        u32 dim, arrayed = 0;
        if (r.dim == "Buffer") dim = 5;
        else if (r.dim == "Texture1D") dim = 0;
        else if (r.dim == "Texture2D") dim = 1;
        else if (r.dim == "Texture3D") dim = 2;
        else if (r.dim == "TextureCube") dim = 3;
        else if (r.dim == "Texture1DArray") dim = 0, arrayed = 1;
        else if (r.dim == "Texture2DArray") dim = 1, arrayed = 1;
        else if (r.dim == "TextureCubeArray") dim = 3, arrayed = 1;
        else Fail("resource dimension " + r.dim);
        if (dim == 0)
            caps_.insert(43); // Sampled1D
        if (dim == 5)
            caps_.insert(46); // SampledBuffer
        if (dim == 3 && arrayed)
            caps_.insert(45); // SampledCubeArray
        return Type(spv::OpTypeImage, {Scalar(r.elem.b), dim, shadow ? 1u : 0u, arrayed, 0, 1, 0});
    }
    const ResVar& ResVarOf(const std::string& name) {
        const Resource& r = Res(name);
        // (samplers by register: a plain and a comparison one may share it, and are one descriptor)
        auto [it, fresh] = res_.try_emplace(r.kind == ResKind::Sampler ? "sampler register " + std::to_string(r.reg) : name);
        if (!fresh)
            return it->second;
        ResVar& v = it->second;
        u32 binding = r.reg;
        if (r.kind == ResKind::Sampler) {
            v.type = Type(spv::OpTypeSampler, {});
            v.id = GlobalVar(v.type, spv::UniformConstant);
            binding += kSpirvSamplerBase;
        } else if (r.kind == ResKind::Texture) {
            v.type = ImageType(r, shadow_textures_.count(name) != 0);
            v.id = GlobalVar(v.type, spv::UniformConstant);
            binding += kSpirvTextureBase;
        } else {
            const u32 arr = NewId();
            Put(types_, spv::OpTypeRuntimeArray, {arr, Scalar(B::Uint)});
            Decorate(arr, spv::ArrayStride, {4});
            const u32 st = NewId();
            Put(types_, spv::OpTypeStruct, {st, arr});
            Decorate(st, spv::Block);
            PutV(decor_, spv::OpMemberDecorate, {st, 0, spv::Offset, 0});
            if (r.kind == ResKind::RawBuffer)
                PutV(decor_, spv::OpMemberDecorate, {st, 0, spv::NonWritable});
            v.type = st;
            v.id = GlobalVar(st, spv::StorageBuffer);
            binding += r.kind == ResKind::RawBuffer ? kSpirvTextureBase : kSpirvUavBase;
        }
        Decorate(v.id, spv::DescriptorSet, {Set()});
        Decorate(v.id, spv::Binding, {binding});
        bindings.push_back({r.kind == ResKind::Sampler ? SpirvBinding::Sampler
                            : r.kind == ResKind::Texture ? (r.dim == "Buffer" ? SpirvBinding::TexelBuffer : SpirvBinding::Texture)
                            : r.kind == ResKind::RawBuffer ? SpirvBinding::ReadBuffer : SpirvBinding::WriteBuffer,
                            binding, r.reg});
        return v;
    }
    u32 WordPtr(const std::string& buffer, V byte_address) {
        const ResVar& b = ResVarOf(buffer);
        V word = byte_address.konst ? ConstU(byte_address.bits >> 2)
                                    : Op(spv::OpShiftRightLogical, {B::Uint, 1}, {byte_address.id, ConstU(2).id});
        EnsureOpen();
        const u32 ptr = NewId();
        Put(body_, spv::OpAccessChain, {Ptr(Scalar(B::Uint), spv::StorageBuffer), ptr, b.id, ConstU(0).id, word.id});
        return ptr;
    }
    static u32 AtomicOp(const std::string& name) {
        const std::string k = name.substr(11);
        if (k == "Add") return spv::OpAtomicIAdd;
        if (k == "And") return spv::OpAtomicAnd;
        if (k == "Or") return spv::OpAtomicOr;
        if (k == "Xor") return spv::OpAtomicXor;
        if (k == "Exchange") return spv::OpAtomicExchange;
        if (k == "Min") return spv::OpAtomicUMin;
        if (k == "Max") return spv::OpAtomicUMax;
        Fail("atomic " + name);
    }
    // The atomic on `ptr`; returns the value that was there.
    V Atomic(const std::string& name, u32 ptr, V value) {
        return Op(AtomicOp(name), {B::Uint, 1}, {ptr, ConstU(1).id /* scope: device */, ConstU(0).id, value.id});
    }

    // ---------------- expressions
    V Binary(const std::string& op, V a, V b) {
        if (op == "&&" || op == "||") {
            const u8 n = std::max(a.t.n, b.t.n);
            a = Convert(a, {B::Bool, n});
            b = Convert(b, {B::Bool, n});
            return Op(op == "&&" ? spv::OpLogicalAnd : spv::OpLogicalOr, a.t, {a.id, b.id});
        }
        const u8 n = std::max(a.t.n, b.t.n);
        const bool cmp = op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=";
        if (op == "<<" || op == ">>") {
            const B tb = a.t.b == B::Bool ? B::Int : a.t.b;
            if (IsF(tb))
                Fail("shift of a float");
            a = Convert(a, {tb, n});
            b = Convert(b, {B::Uint, n});
            // (Direct3D uses the low five bits of the count; SPIR-V leaves larger counts undefined)
            if (b.konst && n == 1)
                b = ConstU(b.bits & 31);
            else
                b = Op(spv::OpBitwiseAnd, b.t, {b.id, Splat(ConstU(31), n).id});
            return Op(op == "<<" ? spv::OpShiftLeftLogical : tb == B::Int ? spv::OpShiftRightArithmetic : spv::OpShiftRightLogical,
                      {tb, n}, {a.id, b.id});
        }
        if (op == "&" || op == "|" || op == "^") {
            const B tb = (a.t.b == B::Bool && b.t.b == B::Bool) ? B::Bool : Promote(a.t.b, b.t.b);
            if (IsF(tb))
                Fail("bitwise op on float");
            a = Convert(a, {tb, n});
            b = Convert(b, {tb, n});
            if (tb == B::Bool)
                return Op(op == "&" ? spv::OpLogicalAnd : op == "|" ? spv::OpLogicalOr : spv::OpLogicalNotEqual, {tb, n}, {a.id, b.id});
            return Op(op == "&" ? spv::OpBitwiseAnd : op == "|" ? spv::OpBitwiseOr : spv::OpBitwiseXor, {tb, n}, {a.id, b.id});
        }
        const B tb = Promote(a.t.b == B::Bool ? B::Int : a.t.b, b.t.b == B::Bool ? B::Int : b.t.b);
        a = Convert(a, {tb, n});
        b = Convert(b, {tb, n});
        const Ty rt{cmp ? B::Bool : tb, n};
        if (IsF(tb)) {
            if (op == "+") return Arith(spv::OpFAdd, rt, a.id, b.id);
            if (op == "-") return Arith(spv::OpFSub, rt, a.id, b.id);
            if (op == "*") return Arith(spv::OpFMul, rt, a.id, b.id);
            if (op == "/") return Op(spv::OpFDiv, rt, {a.id, b.id});
            if (op == "==") return Op(spv::OpFOrdEqual, rt, {a.id, b.id});
            if (op == "!=") return Op(spv::OpFUnordNotEqual, rt, {a.id, b.id});
            if (op == "<") return Op(spv::OpFOrdLessThan, rt, {a.id, b.id});
            if (op == ">") return Op(spv::OpFOrdGreaterThan, rt, {a.id, b.id});
            if (op == ">=") return Op(spv::OpFOrdGreaterThanEqual, rt, {a.id, b.id});
            if (op == "<=") return Op(spv::OpFOrdLessThanEqual, rt, {a.id, b.id});
            Fail("float operator " + op);
        }
        const bool s = tb == B::Int;
        if (op == "+") return Op(spv::OpIAdd, rt, {a.id, b.id});
        if (op == "-") return Op(spv::OpISub, rt, {a.id, b.id});
        if (op == "*") return Op(spv::OpIMul, rt, {a.id, b.id});
        if (op == "/" || op == "%") {
            if (s)
                Fail("signed integer division");
            return Op(op == "/" ? spv::OpUDiv : spv::OpUMod, rt, {a.id, b.id});
        }
        if (op == "==") return Op(spv::OpIEqual, rt, {a.id, b.id});
        if (op == "!=") return Op(spv::OpINotEqual, rt, {a.id, b.id});
        if (op == "<") return Op(s ? spv::OpSLessThan : spv::OpULessThan, rt, {a.id, b.id});
        if (op == ">") return Op(s ? spv::OpSGreaterThan : spv::OpUGreaterThan, rt, {a.id, b.id});
        if (op == ">=") return Op(s ? spv::OpSGreaterThanEqual : spv::OpUGreaterThanEqual, rt, {a.id, b.id});
        if (op == "<=") return Op(s ? spv::OpSLessThanEqual : spv::OpULessThanEqual, rt, {a.id, b.id});
        Fail("integer operator " + op);
    }

    V Eval(const Expr* e) {
        switch (e->k) {
        case Expr::Lit:
            return Const(e->lit_ty.b, e->lit);
        case Expr::Name: {
            if (const Var* v = Lookup(e->op)) {
                if (v->array)
                    Fail("array used as value: " + e->op);
                return Read(*v);
            }
            if (auto f = p_.cbfields.find(e->op); f != p_.cbfields.end() && !f->second.array)
                return CbRead(f->second, nullptr);
            Fail("unknown name " + e->op);
        }
        case Expr::Unary: {
            V v = Eval(e->a[0].get());
            if (e->op == "+")
                return v;
            if (e->op == "-") {
                if (v.konst && v.t.n == 1 && v.t.b != B::Bool)
                    return Const(v.t.b, v.t.b == B::Float ? v.bits ^ 0x80000000u : u32(-s32(v.bits)));
                if (IsF(v.t.b))
                    return Op(spv::OpFNegate, v.t, {v.id});
                v = Convert(v, {v.t.b == B::Bool ? B::Int : v.t.b, v.t.n});
                return Op(spv::OpSNegate, v.t, {v.id});
            }
            if (e->op == "!") {
                v = Convert(v, {B::Bool, v.t.n});
                return Op(spv::OpLogicalNot, v.t, {v.id});
            }
            if (e->op == "~") {
                if (IsF(v.t.b))
                    Fail("~ on a float");
                if (v.t.b == B::Bool)
                    return Op(spv::OpLogicalNot, v.t, {v.id});
                return Op(spv::OpNot, v.t, {v.id});
            }
            Fail("unary " + e->op);
        }
        case Expr::Binary: { // (the left operand first, whatever order the host compiler evaluates arguments in)
            V l = Eval(e->a[0].get());
            V r = Eval(e->a[1].get());
            return Binary(e->op, l, r);
        }
        case Expr::Cond: {
            V c = Eval(e->a[0].get());
            V x = Eval(e->a[1].get()), y = Eval(e->a[2].get());
            const u8 n = std::max(x.t.n, y.t.n);
            const B tb = x.t.b == y.t.b ? x.t.b : Promote(x.t.b, y.t.b);
            x = Convert(x, {tb, n});
            y = Convert(y, {tb, n});
            c = Convert(c, {B::Bool, n});
            return Op(spv::OpSelect, {tb, n}, {c.id, x.id, y.id});
        }
        case Expr::Assign: {
            LValue lv = EvalLValue(e->a[0].get());
            V rhs = Eval(e->a[1].get());
            if (e->op != "=")
                rhs = Binary(e->op.substr(0, e->op.size() - 1), ReadLValue(lv), rhs);
            rhs = Convert(rhs, lv.t);
            WriteLValue(lv, rhs);
            return rhs;
        }
        case Expr::IncDec: {
            LValue lv = EvalLValue(e->a[0].get());
            V old = ReadLValue(lv);
            V one = old.t.b == B::Float ? ConstF(1.0f) : Const(old.t.b, 1);
            V nv = Binary(e->op == "++" ? "+" : "-", old, one);
            WriteLValue(lv, nv);
            return e->post ? old : Convert(nv, lv.t);
        }
        case Expr::Member: {
            if (const Var* mv = MemberVar(e))
                return Read(*mv);
            if (!IsSwizzle(e->op))
                Fail("member " + e->op);
            V v = Eval(e->a[0].get());
            u8 comps[4];
            for (size_t i = 0; i < e->op.size(); i++)
                comps[i] = CompOf(e->op[i]);
            return Swizzle(v, comps, int(e->op.size()));
        }
        case Expr::Index:
            return EvalIndex(e);
        case Expr::Call:
            return EvalCall(e);
        case Expr::Method:
            return EvalMethod(e);
        }
        Fail("expression");
    }

    V EvalIndex(const Expr* e) {
        if (e->a[0]->k == Expr::Name) {
            const std::string& name = e->a[0]->op;
            if (auto f = p_.cbfields.find(name); f != p_.cbfields.end()) {
                V i = Convert(Eval(e->a[1].get()), {B::Uint, 1});
                return CbRead(f->second, &i);
            }
            const Var* v = Lookup(name);
            if (v && v->array)
                return ReadLValue(EvalLValue(e));
        }
        V base = Eval(e->a[0].get());
        V i = Eval(e->a[1].get());
        if (base.t.n == 1)
            Fail("index on a scalar");
        if (i.konst)
            return Op(spv::OpCompositeExtract, {base.t.b, 1}, {base.id, i.bits & 3});
        i = Convert(i, {B::Uint, 1});
        return Op(spv::OpVectorExtractDynamic, {base.t.b, 1}, {base.id, i.id});
    }

    V Arg(const Expr* e, size_t i) { return Eval(e->a[i].get()); }
    V Void() {
        V v;
        v.t = {B::Void, 1};
        return v;
    }
    V EvalCall(const Expr* e) {
        const std::string& n = e->op;
        Ty ct;
        if (ParseScalarType(n, ct)) { // constructors / casts
            if (e->a.size() == 1)
                return Convert(Eval(e->a[0].get()), ct);
            std::vector<u32> parts;
            for (auto& a : e->a) {
                V v = Eval(a.get());
                v = Convert(v, {ct.b, v.t.n});
                for (u8 k = 0; k < v.t.n; k++)
                    parts.push_back(v.t.n == 1 ? v.id : Op(spv::OpCompositeExtract, {ct.b, 1}, {v.id, k}).id);
            }
            if (parts.size() != ct.n)
                Fail("constructor component count");
            EnsureOpen();
            V r;
            r.t = ct;
            r.id = NewId();
            std::vector<u32> o{T(ct), r.id};
            o.insert(o.end(), parts.begin(), parts.end());
            PutV(body_, spv::OpCompositeConstruct, o);
            return r;
        }
        if (n == "asdouble") { // asdouble(low word, high word)
            V lo = Convert(Bits(Arg(e, 0), B::Uint), {B::Uint, 1}), hi = Convert(Bits(Arg(e, 1), B::Uint), {B::Uint, 1});
            if (!float64_)
                return DoubleBitsToFloat(lo, hi);
            V both = Op(spv::OpCompositeConstruct, {B::Uint, 2}, {lo.id, hi.id});
            return Op(spv::OpBitcast, {B::Double, 1}, {both.id});
        }
        if (n == "asuint" && e->a.size() == 3) { // asuint(double, out low word, out high word)
            V d = Convert(Arg(e, 0), {B::Double, 1});
            LValue lo = EvalLValue(e->a[1].get()), hi = EvalLValue(e->a[2].get());
            V l, h;
            if (float64_) {
                V both = Op(spv::OpBitcast, {B::Uint, 2}, {d.id});
                l = Op(spv::OpCompositeExtract, {B::Uint, 1}, {both.id, 0}), h = Op(spv::OpCompositeExtract, {B::Uint, 1}, {both.id, 1});
            } else {
                FloatToDoubleBits(d, l, h);
            }
            WriteLValue(lo, Convert(Bits(l, lo.t.b == B::Bool ? B::Uint : lo.t.b), lo.t));
            WriteLValue(hi, Convert(Bits(h, hi.t.b == B::Bool ? B::Uint : hi.t.b), hi.t));
            return Void();
        }
        if (n == "fma") { // (fused, as Direct3D's: one rounding)
            V a = Arg(e, 0), b = Arg(e, 1), c = Arg(e, 2);
            B tb = Promote(Promote(a.t.b, b.t.b), c.t.b);
            if (!IsF(tb))
                tb = B::Float;
            const Ty t{tb, std::max({a.t.n, b.t.n, c.t.n})};
            a = Convert(a, t), b = Convert(b, t), c = Convert(c, t);
            return Ext(50 /* Fma */, t, {a.id, b.id, c.id});
        }
        if (n == "asfloat" || n == "asuint" || n == "asint")
            return Bits(Arg(e, 0), n == "asfloat" ? B::Float : n == "asuint" ? B::Uint : B::Int);
        auto f1 = [&](u32 inst) {
            V v = Arg(e, 0);
            v = Convert(v, {B::Float, v.t.n});
            return Ext(inst, v.t, {v.id});
        };
        if (n == "saturate") { // (a NaN gives 0, as Direct3D's saturate)
            V v = Arg(e, 0);
            v = Convert(v, {B::Float, v.t.n});
            V lo = Ext(spv::NMax, v.t, {v.id, Splat(ConstF(0.0f), v.t.n).id});
            return Ext(spv::NMin, v.t, {lo.id, Splat(ConstF(1.0f), v.t.n).id});
        }
        if (n == "floor") return f1(spv::Floor);
        if (n == "ceil") return f1(spv::Ceil);
        if (n == "trunc") return f1(spv::Trunc);
        if (n == "round") return f1(spv::RoundEven);
        if (n == "frac") return f1(spv::Fract);
        if (n == "sqrt") return f1(spv::Sqrt);
        if (n == "rsqrt") return f1(spv::InverseSqrt);
        if (n == "exp2") return f1(spv::Exp2);
        if (n == "log2") return f1(spv::Log2);
        if (n == "sin") return f1(spv::Sin);
        if (n == "cos") return f1(spv::Cos);
        if (n == "isnan" || n == "isinf") {
            V v = Arg(e, 0);
            if (!IsF(v.t.b))
                v = Convert(v, {B::Float, v.t.n});
            return Op(n == "isnan" ? spv::OpIsNan : spv::OpIsInf, {B::Bool, v.t.n}, {v.id});
        }
        if (n == "rcp") {
            V v = Arg(e, 0);
            v = Convert(v, {B::Float, v.t.n});
            return Op(spv::OpFDiv, v.t, {Splat(ConstF(1.0f), v.t.n).id, v.id});
        }
        if (n == "abs") {
            V v = Arg(e, 0);
            if (IsF(v.t.b))
                return Ext(spv::FAbs, v.t, {v.id});
            if (v.t.b == B::Uint)
                return v;
            v = Convert(v, {B::Int, v.t.n});
            return Ext(spv::SAbs, v.t, {v.id});
        }
        if (n == "min" || n == "max") {
            V a = Arg(e, 0), b = Arg(e, 1);
            const Ty t{Promote(a.t.b == B::Bool ? B::Int : a.t.b, b.t.b == B::Bool ? B::Int : b.t.b), std::max(a.t.n, b.t.n)};
            a = Convert(a, t);
            b = Convert(b, t);
            return MinMax(n == "min", t, a, b);
        }
        if (n == "clamp") {
            V x = Arg(e, 0), lo = Arg(e, 1), hi = Arg(e, 2);
            const Ty t{Promote(Promote(x.t.b, lo.t.b), hi.t.b), std::max({x.t.n, lo.t.n, hi.t.n})};
            x = Convert(x, t);
            lo = Convert(lo, t);
            hi = Convert(hi, t);
            return MinMax(true, t, MinMax(false, t, x, lo), hi);
        }
        if (n == "mad") {
            V a = Arg(e, 0), b = Arg(e, 1), c = Arg(e, 2);
            const Ty t{Promote(Promote(a.t.b, b.t.b), c.t.b), std::max({a.t.n, b.t.n, c.t.n})};
            a = Convert(a, t);
            b = Convert(b, t);
            c = Convert(c, t);
            if (t.b == B::Float)
                return Arith(spv::OpFAdd, t, Arith(spv::OpFMul, t, a.id, b.id).id, c.id);
            return Op(spv::OpIAdd, t, {Op(spv::OpIMul, t, {a.id, b.id}).id, c.id});
        }
        auto bits1 = [&](u32 op) {
            V v = Bits(Arg(e, 0), B::Uint);
            return Op(op, v.t, {v.id});
        };
        if (n == "countbits") return bits1(spv::OpBitCount);
        if (n == "reversebits") return bits1(spv::OpBitReverse);
        if (n == "firstbithigh" || n == "firstbitlow") { // the bit's index; all ones for zero
            V v = Bits(Arg(e, 0), B::Uint);
            return Ext(n == "firstbithigh" ? spv::FindUMsb : spv::FindILsb, v.t, {v.id});
        }
        if (n == "f32tof16") {
            V v = Arg(e, 0);
            v = Convert(v, {B::Float, v.t.n});
            return PerComponent(v, B::Uint, [&](V x) {
                V two = Op(spv::OpCompositeConstruct, {B::Float, 2}, {x.id, ConstF(0.0f).id});
                return Ext(spv::PackHalf2x16, {B::Uint, 1}, {two.id});
            });
        }
        if (n == "f16tof32") {
            V v = Bits(Arg(e, 0), B::Uint);
            return PerComponent(v, B::Float, [&](V x) {
                V two = Ext(spv::UnpackHalf2x16, {B::Float, 2}, {x.id});
                return Op(spv::OpCompositeExtract, {B::Float, 1}, {two.id, 0});
            });
        }
        if (n == "umul" || n == "imul") { // umul(out hi, out lo, a, b)
            LValue hi = EvalLValue(e->a[0].get()), lo = EvalLValue(e->a[1].get());
            const B b = n == "umul" ? B::Uint : B::Int;
            V x = Convert(Bits(Arg(e, 2), b), {b, 1}), y = Convert(Bits(Arg(e, 3), b), {b, 1});
            const u32 st = Type(spv::OpTypeStruct, {Scalar(b), Scalar(b)});
            EnsureOpen();
            const u32 r = NewId();
            Put(body_, n == "umul" ? spv::OpUMulExtended : spv::OpSMulExtended, {st, r, x.id, y.id});
            V l = Op(spv::OpCompositeExtract, {b, 1}, {r, 0}), h = Op(spv::OpCompositeExtract, {b, 1}, {r, 1});
            WriteLValue(hi, Bits(h, hi.t.b == B::Float ? B::Uint : hi.t.b));
            WriteLValue(lo, Bits(l, lo.t.b == B::Float ? B::Uint : lo.t.b));
            return Void();
        }
        if (n == "GroupMemoryBarrierWithGroupSync" || n == "AllMemoryBarrierWithGroupSync" || n == "DeviceMemoryBarrierWithGroupSync") {
            EnsureOpen();
            const u32 sem = n[0] == 'G' ? 0x108u : 0x148u; // acquire-release | workgroup memory (| uniform memory)
            Put(body_, spv::OpControlBarrier, {ConstU(2).id, ConstU(n[0] == 'G' ? 2 : 1).id, ConstU(sem).id});
            return Void();
        }
        if (n == "GroupMemoryBarrier" || n == "AllMemoryBarrier" || n == "DeviceMemoryBarrier") {
            EnsureOpen();
            Put(body_, spv::OpMemoryBarrier, {ConstU(n[0] == 'G' ? 2 : 1).id, ConstU(n[0] == 'G' ? 0x108u : 0x148u).id});
            return Void();
        }
        if (n.rfind("Interlocked", 0) == 0) { // on groupshared: Interlocked*(smem[i], v [, out original])
            LValue lv = EvalLValue(e->a[0].get());
            if (lv.k != LValue::Element || lv.var->sc != spv::Workgroup)
                Fail(n + " target");
            V v = Convert(Bits(Arg(e, 1), B::Uint), {B::Uint, 1});
            V old = Atomic(n, ElementPtr(*lv.var, lv.index), v);
            if (e->a.size() == 3)
                WriteLValue(EvalLValue(e->a[2].get()), old);
            return Void();
        }
        auto fit = p_.funcs.find(n);
        if (fit == p_.funcs.end())
            Fail("unknown function " + n);
        return CallUser(e, fit->second);
    }
    // Without 64-bit floats: the 32-bit float nearest (rounded toward zero) to the double with these two words, and
    // the double's words for a 32-bit float (exact). Zero, infinities and NaN keep their kind; doubles too small for a
    // float become zero, too large infinity.
    V Sel(V c, V x, V y) { return Op(spv::OpSelect, x.t, {c.id, x.id, y.id}); }
    V DoubleBitsToFloat(V lo, V hi) {
        V sign = Binary("&", hi, ConstU(0x80000000u));
        V e = Binary("&", Binary(">>", hi, ConstU(20)), ConstU(0x7FF));
        V frac = Binary("&", hi, ConstU(0xFFFFF));
        V m = Binary("|", Binary("<<", frac, ConstU(3)), Binary(">>", lo, ConstU(29)));
        V fe = Binary("-", Bits(e, B::Int), ConstI(896)); // (1023 - 127)
        V small = Binary("<=", fe, ConstI(0)), large = Binary(">=", fe, ConstI(255));
        V nan = Binary("&&", Binary("==", e, ConstU(0x7FF)), Binary("!=", Binary("|", frac, lo), ConstU(0)));
        V bits = Binary("|", Binary("<<", Bits(fe, B::Uint), ConstU(23)), m);
        bits = Sel(large, Sel(nan, ConstU(0x7FC00000u), ConstU(0x7F800000u)), bits);
        bits = Sel(small, ConstU(0), bits);
        bits = Binary("|", bits, sign);
        V f = Op(spv::OpBitcast, {B::Float, 1}, {bits.id});
        f.t.b = B::Double;
        return f;
    }
    void FloatToDoubleBits(V d, V& lo, V& hi) {
        d.t.b = B::Float;
        V b = Op(spv::OpBitcast, {B::Uint, 1}, {d.id});
        V sign = Binary("&", b, ConstU(0x80000000u));
        V e = Binary("&", Binary(">>", b, ConstU(23)), ConstU(0xFF));
        V zero = Binary("==", e, ConstU(0)); // (zero, and the tiny denormals with it)
        V m = Sel(zero, ConstU(0), Binary("&", b, ConstU(0x7FFFFF)));
        V de = Sel(zero, ConstU(0), Sel(Binary("==", e, ConstU(0xFF)), ConstU(0x7FF), Binary("+", e, ConstU(896))));
        hi = Binary("|", Binary("|", sign, Binary("<<", de, ConstU(20))), Binary(">>", m, ConstU(3)));
        lo = Binary("<<", m, ConstU(29));
    }
    V MinMax(bool min, Ty t, V a, V b) {
        const u32 inst = IsF(t.b) ? (min ? spv::NMin : spv::NMax)
                       : t.b == B::Int ? (min ? spv::SMin : spv::SMax) : (min ? spv::UMin : spv::UMax);
        return Ext(inst, t, {a.id, b.id});
    }
    template <typename F>
    V PerComponent(V v, B result, F f) {
        if (v.t.n == 1)
            return f(v);
        std::vector<u32> parts;
        for (u8 k = 0; k < v.t.n; k++)
            parts.push_back(f(Op(spv::OpCompositeExtract, {v.t.b, 1}, {v.id, k})).id);
        EnsureOpen();
        V r;
        r.t = {result, v.t.n};
        r.id = NewId();
        std::vector<u32> o{T(r.t), r.id};
        o.insert(o.end(), parts.begin(), parts.end());
        PutV(body_, spv::OpCompositeConstruct, o);
        return r;
    }

    // User functions: `void f()` with parameters and result in private variables (the dialect has no recursion).
    V CallUser(const Expr* e, const Func& f) {
        FuncInfo& fi = fn_[f.name];
        if (!fi.f) {
            fi.f = &f;
            fi.id = NewId();
            for (auto& prm : f.params) {
                Var v;
                v.t = prm.t;
                v.sc = spv::Private;
                v.id = GlobalVar(T(v.t), spv::Private);
                fi.params.push_back(v);
            }
            if (f.ret.b != B::Void) {
                fi.ret.t = f.ret;
                fi.ret.sc = spv::Private;
                fi.ret.id = GlobalVar(T(f.ret), spv::Private);
            }
        }
        if (!fi.queued) {
            fi.queued = true;
            queue_.push_back(&fi);
        }
        if (e->a.size() != f.params.size())
            Fail("argument count for " + f.name);
        std::vector<V> args(f.params.size());
        for (size_t i = 0; i < f.params.size(); i++)
            if (f.params[i].in)
                args[i] = Convert(Eval(e->a[i].get()), f.params[i].t);
        for (size_t i = 0; i < f.params.size(); i++)
            if (f.params[i].in)
                Store(fi.params[i], args[i]);
        EnsureOpen();
        Put(body_, spv::OpFunctionCall, {VoidType(), NewId(), fi.id});
        for (size_t i = 0; i < f.params.size(); i++)
            if (f.params[i].out)
                WriteLValue(EvalLValue(e->a[i].get()), Read(fi.params[i]));
        return f.ret.b == B::Void ? Void() : Read(fi.ret);
    }

    // ---------------- resource methods
    V EvalMethod(const Expr* e) {
        if (e->a[0]->k != Expr::Name)
            Fail("method on expression");
        const std::string& obj = e->a[0]->op;
        const Resource& r = Res(obj);
        const std::string& m = e->op;
        auto arg = [&](size_t i) { return Eval(e->a[i + 1].get()); };
        if (r.kind == ResKind::RawBuffer || r.kind == ResKind::RWRawBuffer) {
            const bool rw = r.kind == ResKind::RWRawBuffer;
            if (m == "Load")
                return Op(spv::OpLoad, {B::Uint, 1}, {WordPtr(obj, Convert(arg(0), {B::Uint, 1}))});
            if (m == "Store" && rw) {
                const u32 ptr = WordPtr(obj, Convert(arg(0), {B::Uint, 1}));
                V v = Convert(Bits(arg(1), B::Uint), {B::Uint, 1});
                EnsureOpen();
                Put(body_, spv::OpStore, {ptr, v.id});
                return Void();
            }
            if (m.rfind("Interlocked", 0) == 0 && rw) {
                const u32 ptr = WordPtr(obj, Convert(arg(0), {B::Uint, 1}));
                V old = Atomic(m, ptr, Convert(Bits(arg(1), B::Uint), {B::Uint, 1}));
                if (e->a.size() == 4)
                    WriteLValue(EvalLValue(e->a[3].get()), old);
                return Void();
            }
            Fail("raw buffer method " + m);
        }
        if (r.kind != ResKind::Texture)
            Fail("method on sampler");
        const ResVar& tex = ResVarOf(obj);
        const Ty rt{r.elem.b, 4};
        auto image = [&] {
            EnsureOpen();
            const u32 id = NewId();
            Put(body_, spv::OpLoad, {tex.type, id, tex.id});
            return id;
        };
        const bool cube = r.dim.rfind("TextureCube", 0) == 0, arrayed = r.dim.find("Array") != std::string::npos;
        const u8 dims = r.dim == "Buffer" || r.dim.rfind("Texture1D", 0) == 0 ? 1 : r.dim == "Texture3D" || cube ? 3 : 2;
        const u8 ncoord = u8(dims + (arrayed ? 1 : 0));
        if (m == "Load") {
            V c = arg(0);
            c = Convert(c, {B::Int, c.t.n});
            if (r.dim == "Buffer")
                return Op(spv::OpImageFetch, rt, {image(), Convert(c, {B::Int, 1}).id});
            if (c.t.n != ncoord + 1)
                Fail("Load coordinate count");
            static const u8 id4[4] = {0, 1, 2, 3};
            V xy = Swizzle(c, id4, ncoord);
            const u8 last = ncoord;
            V lod = Swizzle(c, &last, 1);
            return Op(spv::OpImageFetch, rt, {image(), xy.id, 2 /* Lod */, lod.id});
        }
        if (m == "GetDimensions" && r.dim != "Buffer") {
            const size_t nargs = e->a.size() - 1;
            if (nargs < 3)
                Fail("GetDimensions form");
            caps_.insert(50); // ImageQuery
            V mip = Convert(arg(0), {B::Int, 1});
            const u32 img = image();
            const u8 nsize = u8((cube ? 2 : dims) + (arrayed ? 1 : 0)); // (a cube's size is its face's)
            V size = Op(spv::OpImageQuerySizeLod, {B::Int, nsize}, {img, mip.id});
            V levels = Op(spv::OpImageQueryLevels, {B::Int, 1}, {img});
            for (size_t i = 1; i < nargs; i++) {
                V v = levels;
                if (i != nargs - 1)
                    v = i - 1 >= nsize ? ConstI(1) : nsize == 1 ? size : Op(spv::OpCompositeExtract, {B::Int, 1}, {size.id, u32(i - 1)});
                WriteLValue(EvalLValue(e->a[i + 1].get()), v);
            }
            return Void();
        }
        // Everything else samples: (sampler, coordinates, ...)
        if (e->a.size() < 3 || e->a[1]->k != Expr::Name)
            Fail("sampler expression");
        const ResVar& smp = ResVarOf(e->a[1]->op);
        if (Res(e->a[1]->op).kind != ResKind::Sampler)
            Fail("not a sampler: " + e->a[1]->op);
        auto sampled = [&] {
            const u32 img = image();
            EnsureOpen();
            const u32 s = NewId();
            Put(body_, spv::OpLoad, {smp.type, s, smp.id});
            const u32 id = NewId();
            Put(body_, spv::OpSampledImage, {Type(spv::OpTypeSampledImage, {tex.type}), id, img, s});
            return id;
        };
        V c = arg(1);
        c = Convert(c, {B::Float, c.t.n});
        if (c.t.n < ncoord)
            Fail("texture coordinate count");
        static const u8 id4[4] = {0, 1, 2, 3};
        if (c.t.n > ncoord)
            c = Swizzle(c, id4, ncoord);
        auto ref = [&](size_t i) { return Convert(arg(i), {B::Float, 1}); };
        auto grad = [&](size_t i) {
            V g = arg(i);
            g = Convert(g, {B::Float, g.t.n});
            if (g.t.n < dims)
                Fail("gradient component count");
            return g.t.n > dims ? Swizzle(g, id4, dims) : g;
        };
        if (m == "Sample") {
            if (stage_ != Stage::Pixel) // (no derivatives outside pixel shaders: the top level)
                return Op(spv::OpImageSampleExplicitLod, rt, {sampled(), c.id, 2, ConstF(0.0f).id});
            return Op(spv::OpImageSampleImplicitLod, rt, {sampled(), c.id});
        }
        if (m == "SampleBias") {
            V bias = ref(2);
            if (stage_ != Stage::Pixel)
                return Op(spv::OpImageSampleExplicitLod, rt, {sampled(), c.id, 2, ConstF(0.0f).id});
            return Op(spv::OpImageSampleImplicitLod, rt, {sampled(), c.id, 1 /* Bias */, bias.id});
        }
        if (m == "SampleLevel") {
            V lod = ref(2);
            return Op(spv::OpImageSampleExplicitLod, rt, {sampled(), c.id, 2, lod.id});
        }
        if (m == "SampleGrad") {
            V dx = grad(2), dy = grad(3);
            return Op(spv::OpImageSampleExplicitLod, rt, {sampled(), c.id, 4 /* Grad */, dx.id, dy.id});
        }
        if (m == "SampleCmp" || m == "SampleCmpLevelZero") {
            V d = ref(2);
            if (m == "SampleCmp" && stage_ == Stage::Pixel)
                return Op(spv::OpImageSampleDrefImplicitLod, {B::Float, 1}, {sampled(), c.id, d.id});
            return Op(spv::OpImageSampleDrefExplicitLod, {B::Float, 1}, {sampled(), c.id, d.id, 2, ConstF(0.0f).id});
        }
        if (m == "GatherRed" || m == "GatherGreen" || m == "GatherBlue" || m == "GatherAlpha")
            return Op(spv::OpImageGather, rt,
                      {sampled(), c.id, ConstI(m == "GatherRed" ? 0 : m == "GatherGreen" ? 1 : m == "GatherBlue" ? 2 : 3).id});
        if (m == "GatherCmp") {
            V d = ref(2);
            return Op(spv::OpImageDrefGather, {B::Float, 4}, {sampled(), c.id, d.id});
        }
        if (m == "CalculateLevelOfDetail") { // the level actually sampled
            if (stage_ != Stage::Pixel)
                return ConstF(0.0f);
            caps_.insert(50);
            V both = Op(spv::OpImageQueryLod, {B::Float, 2}, {sampled(), c.id});
            return Op(spv::OpCompositeExtract, {B::Float, 1}, {both.id, 0});
        }
        Fail("texture method " + m);
    }

    // ---------------- statements
    struct Breakable {
        u32 merge = 0, cont = 0; // cont 0: a switch
        bool unrolled = false;
    };
    std::vector<Breakable> breakables_;
    V Cond(const Expr* e) { return Convert(Eval(e), {B::Bool, 1}); }
    void CompileStmt(const Stmt* s) {
        if (!s)
            return;
        switch (s->k) {
        case Stmt::Block:
            scopes_.emplace_back();
            for (auto& b : s->body)
                CompileStmt(b.get());
            scopes_.pop_back();
            return;
        case Stmt::ExprS:
            Eval(s->e.get());
            return;
        case Stmt::Decl:
            for (auto& d : s->decls) {
                if (!d.struct_name.empty()) { // the entry point's output struct: one local per member
                    if (d.struct_name != main_ret_struct_ || !out_vars_.empty())
                        Fail("struct local " + d.name);
                    out_members_ = p_.structs.at(d.struct_name);
                    for (auto& m : out_members_) {
                        Var v;
                        v.t = m.t;
                        v.id = LocalVar(T(v.t));
                        out_vars_.push_back(v);
                        scopes_.back()[d.name + "." + m.name] = v;
                    }
                    DeclareOutputs();
                    continue;
                }
                Var v;
                v.t = d.t;
                v.array = d.array;
                v.id = LocalVar(VarType(v));
                if (d.init && !d.array)
                    Store(v, Convert(Eval(d.init.get()), v.t));
                scopes_.back()[d.name] = v;
            }
            return;
        case Stmt::If: {
            V c = Cond(s->e.get());
            const u32 then_l = NewId(), else_l = s->body.size() > 1 ? NewId() : 0, merge = NewId();
            EnsureOpen();
            Put(body_, spv::OpSelectionMerge, {merge, 0});
            Emit(spv::OpBranchConditional, {c.id, then_l, else_l ? else_l : merge});
            Label(then_l);
            CompileStmt(s->body[0].get());
            if (!terminated_)
                Emit(spv::OpBranch, {merge});
            if (else_l) {
                Label(else_l);
                CompileStmt(s->body[1].get());
                if (!terminated_)
                    Emit(spv::OpBranch, {merge});
            }
            Label(merge);
            return;
        }
        case Stmt::For:
            CompileFor(s);
            return;
        case Stmt::Switch: {
            V v = Convert(Bits(Eval(s->e.get()), B::Uint), {B::Uint, 1});
            const u32 merge = NewId();
            std::vector<u32> labels(s->cases.size());
            u32 def = merge;
            std::vector<u32> ops{v.id, 0};
            for (size_t i = 0; i < s->cases.size(); i++) {
                labels[i] = NewId();
                for (s64 l : s->cases[i].first) {
                    if (l == INT64_MIN) {
                        def = labels[i];
                    } else {
                        ops.push_back(u32(l));
                        ops.push_back(labels[i]);
                    }
                }
            }
            ops[1] = def;
            EnsureOpen();
            Put(body_, spv::OpSelectionMerge, {merge, 0});
            PutV(body_, spv::OpSwitch, ops);
            terminated_ = true;
            breakables_.push_back({merge, 0});
            for (size_t i = 0; i < s->cases.size(); i++) {
                Label(labels[i]);
                scopes_.emplace_back();
                for (auto& b : s->cases[i].second)
                    CompileStmt(b.get());
                scopes_.pop_back();
                if (!terminated_) // (falls through to the next case, or out after the last)
                    Emit(spv::OpBranch, {i + 1 < s->cases.size() ? labels[i + 1] : merge});
            }
            breakables_.pop_back();
            Label(merge);
            return;
        }
        case Stmt::Break:
            if (breakables_.empty() || breakables_.back().unrolled)
                Fail("break outside a loop or in an unrolled loop");
            EnsureOpen();
            Emit(spv::OpBranch, {breakables_.back().merge});
            return;
        case Stmt::Continue:
            for (auto it = breakables_.rbegin(); it != breakables_.rend(); ++it)
                if (it->cont || it->unrolled) {
                    if (it->unrolled)
                        Fail("continue in an unrolled loop");
                    EnsureOpen();
                    Emit(spv::OpBranch, {it->cont});
                    return;
                }
            Fail("continue outside a loop");
        case Stmt::Discard:
            EnsureOpen();
            uses_kill_ = true;
            Emit(spv::OpKill, {});
            return;
        case Stmt::Return:
            if (s->e && in_main_ && !main_ret_struct_.empty()) {
                // "return o;": the output struct's members are copied out below
            } else if (s->e) {
                if (!cur_fn_ || cur_fn_->f->ret.b == B::Void)
                    Fail("return value outside a function");
                Store(cur_fn_->ret, Convert(Eval(s->e.get()), cur_fn_->ret.t));
            }
            EnsureOpen();
            if (in_main_)
                WriteOutputs();
            Emit(spv::OpReturn, {});
            return;
        }
    }
    void CompileFor(const Stmt* s) {
        scopes_.emplace_back();
        const Stmt* init = s->body[0].get();
        if (s->unroll && init && init->k == Stmt::Decl && init->decls.size() == 1 && init->decls[0].init &&
            init->decls[0].init->k == Expr::Lit && s->e && s->e->k == Expr::Binary && s->e->op == "<" &&
            s->e->a[0]->k == Expr::Name && s->e->a[0]->op == init->decls[0].name && s->e->a[1]->k == Expr::Lit &&
            s->inc && s->inc->k == Expr::IncDec && s->inc->op == "++") {
            const u32 from = init->decls[0].init->lit, to = s->e->a[1]->lit;
            if (to - from > 64)
                Fail("unroll too long");
            for (u32 i = from; i < to; i++) {
                Var c;
                c.konst = true;
                c.t = init->decls[0].t;
                c.value = Const(c.t.b, i);
                scopes_.back()[init->decls[0].name] = c;
                breakables_.push_back({0, 0, true});
                CompileStmt(s->body[1].get());
                breakables_.pop_back();
            }
            scopes_.pop_back();
            return;
        }
        CompileStmt(init);
        const u32 head = NewId(), test = NewId(), body = NewId(), cont = NewId(), merge = NewId();
        EnsureOpen();
        Emit(spv::OpBranch, {head});
        Label(head);
        Put(body_, spv::OpLoopMerge, {merge, cont, 0});
        Emit(spv::OpBranch, {test});
        Label(test);
        if (s->e) {
            V c = Cond(s->e.get());
            Emit(spv::OpBranchConditional, {c.id, body, merge});
        } else {
            Emit(spv::OpBranch, {body});
        }
        Label(body);
        breakables_.push_back({merge, cont});
        CompileStmt(s->body[1].get());
        breakables_.pop_back();
        if (!terminated_)
            Emit(spv::OpBranch, {cont});
        Label(cont);
        if (s->inc)
            Eval(s->inc.get());
        Emit(spv::OpBranch, {head});
        Label(merge);
        scopes_.pop_back();
    }

    // ---------------- the entry point's inputs and outputs
    static std::pair<std::string, u32> SplitSemantic(const std::string& sem) {
        size_t e = sem.size();
        while (e > 0 && std::isdigit(u8(sem[e - 1])))
            e--;
        return {sem.substr(0, e), e < sem.size() ? u32(std::stoul(sem.substr(e))) : 0u};
    }
    void DeclareMainParam(const Param& prm) {
        if (!prm.struct_name.empty()) { // vertex / pixel inputs
            if (stage_ == Stage::Compute)
                Fail("struct parameter");
            for (const StructMember& m : p_.structs.at(prm.struct_name)) {
                Var v;
                v.t = m.t;
                v.sc = spv::Input;
                auto [name, index] = SplitSemantic(m.semantic);
                if (name == "SV_VertexID" || name == "SV_InstanceID") {
                    // (the built-ins are signed integers; the dialect's members are uint)
                    const u32 in = GlobalVar(Scalar(B::Int), spv::Input);
                    Decorate(in, spv::BuiltIn, {name == "SV_VertexID" ? u32(spv::VertexIndex) : u32(spv::InstanceIndex)});
                    v.konst = true;
                    V raw = Op(spv::OpLoad, {B::Int, 1}, {in});
                    v.value = Convert(raw, m.t);
                } else if (name == "SV_Position" && stage_ == Stage::Pixel) {
                    v.id = GlobalVar(T(m.t), spv::Input);
                    Decorate(v.id, spv::BuiltIn, {spv::FragCoord});
                    v.frag_coord = m.t.n == 4;
                } else if (name == "SV_IsFrontFace") {
                    const u32 in = GlobalVar(Scalar(B::Bool), spv::Input);
                    Decorate(in, spv::BuiltIn, {spv::FrontFacing});
                    v.konst = true;
                    v.value = Convert(Op(spv::OpLoad, {B::Bool, 1}, {in}), m.t);
                } else if (name == "ATTR") {
                    v.id = GlobalVar(T(m.t), spv::Input);
                    Decorate(v.id, spv::Location, {index});
                    if (stage_ == Stage::Pixel) {
                        if (m.t.b != B::Float || m.interp == 1)
                            Decorate(v.id, spv::Flat);
                        else if (m.interp == 3)
                            Decorate(v.id, spv::NoPerspective);
                    }
                } else {
                    Fail("input semantic " + m.semantic);
                }
                scopes_.back()[prm.name + "." + m.name] = v;
            }
            return;
        }
        u32 builtin;
        if (prm.semantic == "SV_GroupThreadID") builtin = spv::LocalInvocationId;
        else if (prm.semantic == "SV_GroupID") builtin = spv::WorkgroupId;
        else if (prm.semantic == "SV_DispatchThreadID") builtin = spv::GlobalInvocationId;
        else if (prm.semantic == "SV_GroupIndex") builtin = spv::LocalInvocationIndex;
        else Fail("unsupported semantic " + prm.semantic);
        const Ty full{B::Uint, u8(builtin == spv::LocalInvocationIndex ? 1 : 3)};
        const u32 in = GlobalVar(T(full), spv::Input);
        Decorate(in, spv::BuiltIn, {builtin});
        Var v;
        v.t = prm.t;
        v.konst = true;
        v.value = Convert(Op(spv::OpLoad, full, {in}), {prm.t.b, std::min(prm.t.n, full.n)});
        if (v.value.t.n != prm.t.n)
            Fail("built-in size for " + prm.semantic);
        scopes_.back()[prm.name] = v;
    }
    void DeclareOutputs() {
        for (const StructMember& m : out_members_) {
            auto [name, index] = SplitSemantic(m.semantic);
            const u32 out = GlobalVar(T(m.t), spv::Output);
            if (name == "SV_Position" && stage_ == Stage::Vertex) {
                Decorate(out, spv::BuiltIn, {spv::Position});
            } else if (name == "SV_Depth" && stage_ == Stage::Pixel) {
                Decorate(out, spv::BuiltIn, {spv::FragDepth});
                depth_out_ = true;
            } else if (name == "SV_Target" && stage_ == Stage::Pixel) {
                Decorate(out, spv::Location, {index});
            } else if (name == "ATTR" && stage_ == Stage::Vertex) {
                Decorate(out, spv::Location, {index});
                if (m.t.b != B::Float || m.interp == 1)
                    Decorate(out, spv::Flat);
                else if (m.interp == 3)
                    Decorate(out, spv::NoPerspective);
            } else {
                Fail("output semantic " + m.semantic);
            }
            out_targets_.push_back(out);
        }
    }
    void WriteOutputs() {
        for (size_t i = 0; i < out_vars_.size(); i++) {
            V v = Op(spv::OpLoad, out_vars_[i].t, {out_vars_[i].id});
            Put(body_, spv::OpStore, {out_targets_[i], v.id});
        }
    }

    // ---------------- functions and the module
    void BeginFunction(u32 id, u32 fn_type, u32 control = 0) {
        body_.clear();
        locals_.clear();
        Put(funcs_, spv::OpFunction, {VoidType(), id, control, fn_type});
        Put(funcs_, spv::OpLabel, {NewId()});
        terminated_ = false;
    }
    void EndFunction() {
        if (!terminated_)
            Emit(spv::OpUnreachable, {});
        funcs_.insert(funcs_.end(), locals_.begin(), locals_.end());
        funcs_.insert(funcs_.end(), body_.begin(), body_.end());
        Put(funcs_, spv::OpFunctionEnd, {});
    }
    static void PutString(std::vector<u32>& w, const char* s) {
        const size_t n = std::strlen(s) + 1;
        for (size_t i = 0; i < n; i += 4) {
            u32 x = 0;
            for (size_t k = 0; k < 4 && i + k < n; k++)
                x |= u32(u8(s[i + k])) << (8 * k);
            w.push_back(x);
        }
        if (n % 4 == 0)
            ; // (the terminator filled its own word)
    }
    std::vector<u32> Assemble(const Func& main) {
        std::vector<u32> out{0x07230203u, 0x00010300u, 0, next_id_, 0};
        Put(out, spv::OpCapability, {1}); // Shader
        for (u32 c : caps_)
            Put(out, spv::OpCapability, {c});
        {
            std::vector<u32> o{glsl_};
            PutString(o, "GLSL.std.450");
            PutV(out, spv::OpExtInstImport, o);
        }
        Put(out, spv::OpMemoryModel, {0, 1}); // logical, GLSL450
        {
            std::vector<u32> o{stage_ == Stage::Vertex ? 0u : stage_ == Stage::Pixel ? 4u : 5u, main_id_};
            PutString(o, "main");
            o.insert(o.end(), interface_.begin(), interface_.end());
            PutV(out, spv::OpEntryPoint, o);
        }
        if (stage_ == Stage::Pixel) {
            Put(out, spv::OpExecutionMode, {main_id_, 7}); // OriginUpperLeft
            if (depth_out_)
                Put(out, spv::OpExecutionMode, {main_id_, 12}); // DepthReplacing
        } else if (stage_ == Stage::Compute) {
            Put(out, spv::OpExecutionMode, {main_id_, 17, main.numthreads[0], main.numthreads[1], main.numthreads[2]}); // LocalSize
        }
        out.insert(out.end(), decor_.begin(), decor_.end());
        out.insert(out.end(), types_.begin(), types_.end());
        out.insert(out.end(), funcs_.begin(), funcs_.end());
        out[3] = next_id_;
        return out;
    }
};

} // namespace

u64 SpirvGeneratorStamp() {
    static const u64 stamp = [] {
        u64 h = 0xCBF29CE484222325ull;
        for (const char* p = __DATE__ " " __TIME__; *p; p++)
            h = (h ^ u8(*p)) * 0x100000001B3ull;
        return h;
    }();
    return stamp;
}

bool CompileHlslToSpirv(const std::string& source, Stage stage, std::vector<u32>& out, std::string& err,
                        std::vector<SpirvBinding>* bindings, u32* doubles, bool float64) {
    try {
        if (doubles) { // lines with double arithmetic (the caller may want to say so)
            *doubles = 0;
            for (size_t at = 0; (at = source.find("asdouble(", at)) != std::string::npos; at = source.find('\n', at))
                (*doubles)++;
        }
        Parser p(Lex(source));
        p.ParseProgram();
        SpirvGen g(p, stage, float64);
        out = g.Run();
        if (bindings)
            *bindings = std::move(g.bindings);
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

} // namespace gpu::dxbc
