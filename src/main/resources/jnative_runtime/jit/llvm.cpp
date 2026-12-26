// Builds the optimized version of one hot function from the bitcode embedded in the program.
// The module defines functions only: every global variable stays the one of the running program.
#include "llvm.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/ProfileSummaryInfo.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/DiagnosticPrinter.h"
#include "llvm/IR/GVMaterializer.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ProfDataUtils.h"
#include "llvm/IR/ProfileSummary.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Linker/IRMover.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/ProfileData/InstrProf.h"
#include "llvm/ProfileData/ProfileCommon.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/CallPromotionUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include <atomic>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <setjmp.h>
#include <sys/mman.h>
#include <zlib.h>

using namespace llvm;

namespace {

const JnLlvmHost *Host;
size_t CacheLimit;

// An internal error of LLVM must not end the program: the compile is abandoned with all its memory, and no other follows.
std::atomic<bool> Broken;
thread_local jmp_buf *Abandon;
thread_local char Fatal[200];

void failed(void *, const char *Reason, bool) {
    if (!Abandon) return;
    snprintf(Fatal, sizeof(Fatal), "LLVM failed: %s", Reason);
    Broken = true;
    longjmp(*Abandon, 1);
}

std::string Cpu, Features;

// ---------------------------------------------------------------- bitcode of the units

struct Raw {
    std::unique_ptr<char[]> Own;
    StringRef Data;
};

std::mutex CacheLock;
std::list<std::pair<uint32_t, std::shared_ptr<Raw>>> Cache;  // most recently used first
size_t CacheSize;

std::shared_ptr<Raw> unitData(uint32_t Unit) {
    {
        std::lock_guard<std::mutex> Hold(CacheLock);
        for (auto I = Cache.begin(); I != Cache.end(); ++I) {
            if (I->first != Unit) continue;
            Cache.splice(Cache.begin(), Cache, I);
            return Cache.front().second;
        }
    }
    size_t Size = 0, RawSize = 0;
    const void *Data = Host->unit(Unit, &Size, &RawSize);
    if (!Data) return nullptr;
    auto R = std::make_shared<Raw>();
    if (RawSize == 0) {
        R->Data = StringRef(static_cast<const char *>(Data), Size);
        return R;
    }
    R->Own.reset(new char[RawSize]);
    uLongf Got = RawSize;
    if (uncompress(reinterpret_cast<Bytef *>(R->Own.get()), &Got, static_cast<const Bytef *>(Data), Size) != Z_OK
        || Got != RawSize) return nullptr;
    // The packed pages belong to the file of the program and can be read again.
    uintptr_t First = alignTo(reinterpret_cast<uintptr_t>(Data), 4096);
    uintptr_t Last = alignDown(reinterpret_cast<uintptr_t>(Data) + Size, 4096);
    if (First < Last) madvise(reinterpret_cast<void *>(First), Last - First, MADV_DONTNEED);
    R->Data = StringRef(R->Own.get(), RawSize);
    std::lock_guard<std::mutex> Hold(CacheLock);
    Cache.emplace_front(Unit, R);
    CacheSize += RawSize;
    while (CacheSize > CacheLimit && Cache.size() > 1) {
        CacheSize -= Cache.back().second->Data.size();
        Cache.pop_back();
    }
    return R;
}

// ---------------------------------------------------------------- building the module

struct Source {
    uint32_t Unit;
    std::shared_ptr<Raw> Data;
    std::unique_ptr<Module> M;
    std::vector<GlobalValue *> Link;
    DenseMap<Function *, bool> Admitted;
    std::vector<Function *> Order;  // the admitted functions
    DenseMap<GlobalVariable *, bool> Globals;
};

struct Candidate {
    std::string Name;
    double Limit;
};

struct Target {
    std::string Name;
    uint64_t Count;
};

class Builder {
public:
    Builder(const JnCompile &R, JnCompiled &Result, TargetMachine &TM) : R(R), Result(Result), TM(TM) {
        Ctx.setDiscardValueNames(true);
        Ctx.setDiagnosticHandlerCallBack([](const DiagnosticInfo *D, void *Text) {
            if (D->getSeverity() != DS_Error) return;
            raw_string_ostream Out(*static_cast<std::string *>(Text));
            DiagnosticPrinterRawOStream Printer(Out);
            D->print(Printer);
        }, &Diagnostic);
        for (size_t I = 0; I < R.edge_count; I++) {
            Callers[R.edges[I].callee].push_back(&R.edges[I]);
        }
        Out = std::make_unique<Module>(R.root, Ctx);
        Out->setTargetTriple(TM.getTargetTriple());
        Out->setDataLayout(TM.createDataLayout());
        Mover = std::make_unique<IRMover>(*Out);
    }

    bool run();

private:
    LLVMContext Ctx;
    const JnCompile &R;
    JnCompiled &Result;
    TargetMachine &TM;
    std::string Diagnostic;
    std::string Reason;
    std::unique_ptr<Module> Out;
    std::unique_ptr<IRMover> Mover;
    std::vector<std::unique_ptr<Source>> Round;
    StringMap<SmallVector<const JnEdge *, 4>> Callers;
    StringSet<> Tree;    // functions whose calls count as calls of the root
    StringSet<> Refused;
    std::vector<Candidate> Queue;
    DenseSet<CallBase *> Decided;   // virtual calls that were looked at
    DenseSet<CallBase *> Promoted;  // direct calls behind a guard
    size_t Budget = 40000;
    size_t HotCalls = 0;
    struct Field {
        uint64_t Address;
        uint64_t Ready;  // the flag of its class, or 0
    };
    std::map<std::string, Field> Finals;  // by symbol
    std::set<uint64_t> Objects;           // the objects in them
    size_t Settled = 0;

    bool fail(const Twine &Why) {
        std::string Text = (Diagnostic.empty() ? Why : Why + ": " + Diagnostic).str();
        snprintf(Result.error, sizeof(Result.error), "%s", Text.c_str());
        return false;
    }
    bool no(const Twine &Why) {
        Reason = Why.str();
        return false;
    }

    uint32_t weightOf(StringRef Callee) {
        auto I = Callers.find(Callee);
        uint32_t W = 0;
        if (I != Callers.end()) {
            for (const JnEdge *E : I->second) if (Tree.contains(E->caller)) W += E->weight;
        }
        return W;
    }

    Source *open(uint32_t Unit);
    bool externalize(Source &S, GlobalVariable &G);
    bool reference(Source &S, Function &F, std::vector<std::string> &Calls);
    bool admit(Source &S, Function &F, std::vector<std::string> &Calls);
    void dismiss(Source &S, size_t Admitted, size_t Linked);
    bool import(StringRef Name, bool Root, double Limit);
    bool importQueue();
    bool link();
    int promoteSampled();
    void sampledTargets(Function &F, CallBase &CB, const StringSet<> &Direct, std::vector<Target> &Targets);
    void countGuard(CallBase &Call, int Which);
    int promote(CallBase &CB, ArrayRef<Target> Targets, uint64_t Total);
    void collectSites(std::vector<BasicBlock *> &Blocks, std::vector<CallBase *> &Sites);
    void instrument();
    bool applyCounts();
    void markHotCalls();
    Constant *constantOf(Instruction &I);
    void settle();
    bool worthwhile();
    bool check();
    void optimize();
    bool emit();
};

Source *Builder::open(uint32_t Unit) {
    for (auto &S : Round) if (S->Unit == Unit) return S.get();
    auto S = std::make_unique<Source>();
    S->Unit = Unit;
    S->Data = unitData(Unit);
    if (!S->Data) return nullptr;
    auto M = getLazyBitcodeModule(MemoryBufferRef(S->Data->Data, "unit"), Ctx, true, true);
    if (!M) {
        no(toString(M.takeError()));
        return nullptr;
    }
    S->M = std::move(*M);
    if (Error E = S->M->materializeMetadata()) {
        no(toString(std::move(E)));
        return nullptr;
    }
    StripDebugInfo(*S->M);
    if (!Out->getProfileSummary(false) && !R.counts) {
        if (Metadata *P = S->M->getProfileSummary(false)) Out->setProfileSummary(P, ProfileSummary::PSK_Instr);
    }
    if (NamedMDNode *Flags = S->M->getModuleFlagsMetadata()) Flags->eraseFromParent();
    Round.push_back(std::move(S));
    return Round.back().get();
}

// The running program owns every variable, so the module only gets its address.
bool Builder::externalize(Source &S, GlobalVariable &G) {
    auto Known = S.Globals.find(&G);
    if (Known != S.Globals.end()) return Known->second;
    S.Globals[&G] = true;
    if (G.getName().starts_with(JN_SYMBOL_ADDRESS) || G.getName().starts_with("llvm.")) return true;
    // A literal has no identity: a copy is as good, and the linker may have merged the original.
    if (G.isConstant() && G.hasLocalLinkage() && G.hasGlobalUnnamedAddr() && G.hasInitializer()
        && (isa<ConstantData>(G.getInitializer()))) return true;
    if (G.getName().starts_with(JN_SYMBOL_LOOP)) {
        G.setComdat(nullptr);
        G.setInitializer(nullptr);
        G.setLinkage(GlobalValue::ExternalLinkage);
        G.setVisibility(GlobalValue::DefaultVisibility);
        G.setDSOLocal(true);
        G.setSection("");
        return true;
    }
    bool Local = G.hasLocalLinkage();
    std::string Name = (G.hasPrivateLinkage() ? ".L" + G.getName() : Twine(G.getName())).str();
    std::string File = S.M->getSourceFileName();
    const char *Scope = Local ? File.c_str() : nullptr;
    std::string Symbol;
    if (G.isThreadLocal()) {
        int64_t Offset;
        // A private name becomes an ordinary one when other units of the program use the variable.
        if (!Host->tls_offset(Name.c_str(), Scope, &Offset)
            && !Host->tls_offset(G.getName().str().c_str(), Scope, &Offset)) return S.Globals[&G] = no("no thread-local " + Name);
        Symbol = JN_SYMBOL_TLS + utohexstr(static_cast<uint64_t>(Offset));
        G.setThreadLocalMode(GlobalValue::LocalExecTLSModel);
    } else {
        uint64_t Address = 0;
        if (!Host->data_address(Name.c_str(), Scope, &Address)
            && !(G.hasPrivateLinkage() && Host->data_address(G.getName().str().c_str(), Scope, &Address))) {
            if (!Local && Host->has_function(Name.c_str())) {
                // A variable of a shared library: far away, so it is reached through a table of addresses.
                G.setDSOLocal(false);
                return true;
            }
            if (!G.hasExternalWeakLinkage()) return S.Globals[&G] = no("no address for " + Name);
        }
        Symbol = JN_SYMBOL_ADDRESS + utohexstr(Address);
        if (R.settled && Address) {
            uint64_t Ready = 0;
            Attribute Final = G.getAttribute(JN_FINAL_FIELD);
            if (G.getName().ends_with(JN_CLASS_READY)) Finals[Symbol] = {Address, Address};
            else if (Final.isValid() && (Final.getValueAsString().empty()
                     || Host->data_address(Final.getValueAsString().str().c_str(), nullptr, &Ready))) Finals[Symbol] = {Address, Ready};
        }
    }
    if (GlobalVariable *Same = S.M->getGlobalVariable(Symbol, true)) {
        G.replaceAllUsesWith(Same);
        return true;
    }
    G.setComdat(nullptr);
    if (G.hasInitializer()) G.setInitializer(nullptr);
    G.setLinkage(GlobalValue::ExternalLinkage);
    G.setVisibility(GlobalValue::DefaultVisibility);
    G.setDSOLocal(true);
    G.clearMetadata();
    G.setName(Symbol);
    return true;
}

// Functions with a stable symbol stay calls into the program; all others need a private copy.
bool Builder::reference(Source &S, Function &F, std::vector<std::string> &Calls) {
    if (F.isIntrinsic()) return true;
    if (F.hasLocalLinkage()) return admit(S, F, Calls);
    if (F.hasHiddenVisibility() || F.hasLinkOnceODRLinkage()) {
        if (F.isDeclaration() && !F.isMaterializable()) {
            // Defined in another C file: reachable only while the linker kept its symbol global.
            if (!Host->has_function(F.getName().str().c_str())) return no("no body for " + F.getName());
            F.setVisibility(GlobalValue::DefaultVisibility);
            return true;
        }
        return admit(S, F, Calls);
    }
    if (F.hasExternalWeakLinkage()) return true;
    // These were inlined everywhere: the program has only their bitcode.
    if (!F.getName().starts_with(JN_RECORDED) && !Host->has_function(F.getName().str().c_str())) {
        return no("no address for " + F.getName());
    }
    Calls.push_back(F.getName().str());
    return true;
}

void Builder::dismiss(Source &S, size_t Admitted, size_t Linked) {
    for (size_t I = Admitted; I < S.Order.size(); I++) S.Admitted.erase(S.Order[I]);
    S.Order.resize(Admitted);
    S.Link.resize(Linked);
}

bool Builder::admit(Source &S, Function &F, std::vector<std::string> &Calls) {
    auto Known = S.Admitted.find(&F);
    if (Known != S.Admitted.end()) return Known->second;
    size_t Admitted = S.Order.size(), Linked = S.Link.size();
    S.Admitted[&F] = true;  // for recursion
    S.Order.push_back(&F);
    auto Refuse = [&]() {
        // What was admitted meanwhile may have relied on this function.
        dismiss(S, Admitted, Linked);
        return S.Admitted[&F] = false;
    };
    auto Reject = [&](const Twine &Why) {
        no(Why);
        return Refuse();
    };
    if (F.isDeclaration() && !F.isMaterializable()) return Reject("no body for " + F.getName());
    if (F.isInterposable() && !F.hasLinkOnceODRLinkage()) return Reject(F.getName() + " is replaceable");
    if (Error E = F.materialize()) return Reject(toString(std::move(E)));
    if (F.hasFnAttribute(Attribute::Naked) || F.callsFunctionThatReturnsTwice()) {
        return Reject(F.getName() + " cannot be copied");
    }
    SmallVector<Value *, 32> Work;
    SmallPtrSet<Value *, 32> Seen;
    if (F.hasPersonalityFn()) Work.push_back(F.getPersonalityFn());
    for (Instruction &I : instructions(F)) {
        for (Value *V : I.operands()) if (isa<Constant>(V)) Work.push_back(V);
    }
    while (!Work.empty()) {
        Value *V = Work.pop_back_val();
        if (!Seen.insert(V).second) continue;
        if (isa<BlockAddress>(V) || isa<GlobalAlias>(V) || isa<GlobalIFunc>(V)) {
            return Reject(F.getName() + " uses an address that cannot be copied");
        }
        if (auto *G = dyn_cast<GlobalVariable>(V)) {
            if (!externalize(S, *G)) return Refuse();
        } else if (auto *Callee = dyn_cast<Function>(V)) {
            if (Callee != &F && !reference(S, *Callee, Calls)) return Refuse();
        } else if (auto *C = dyn_cast<Constant>(V)) {
            for (Value *Op : C->operands()) Work.push_back(Op);
        }
    }
    if (!F.hasLocalLinkage()) {
        F.setComdat(nullptr);
        F.setVisibility(GlobalValue::DefaultVisibility);
        if (F.hasLinkOnceODRLinkage()) S.Link.push_back(&F);
    }
    return true;
}

bool Builder::import(StringRef Name, bool Root, double Limit) {
    if (Function *Have = Out->getFunction(Name)) if (!Have->isDeclaration()) return true;
    if (Refused.contains(Name)) return false;
    std::string Text = Name.str();
    uint32_t Unit, Size;
    if (!Host->find_function(Text.c_str(), &Unit, &Size)) {
        Refused.insert(Name);
        return no("no bitcode for " + Name);
    }
    if (!Root && Size > Limit) return no("too large");
    Source *S = open(Unit);
    Function *F = S ? S->M->getFunction(Name) : nullptr;
    if (F && is_contained(S->Link, F)) return true;
    std::vector<std::string> Calls;
    bool Leave = F && !Root && (F->hasFnAttribute(Attribute::NoInline) || F->hasFnAttribute(Attribute::Cold) || F->doesNotReturn());
    size_t Admitted = S ? S->Order.size() : 0, Linked = S ? S->Link.size() : 0;
    if (!F || Leave || !admit(*S, *F, Calls)) {
        Refused.insert(Name);
        return F ? false : no("no bitcode for " + Name);
    }
    // The static functions it needs come along.
    size_t Count = Admitted == S->Order.size() ? F->getInstructionCount() : 0;
    for (size_t I = Admitted; I < S->Order.size(); I++) Count += S->Order[I]->getInstructionCount();
    if (!Root && (Count > Limit * 2 || Count > Budget)) {
        dismiss(*S, Admitted, Linked);
        return no("too large");
    }
    Budget -= std::min(Budget, Count);
    F->setLinkage(Root ? GlobalValue::ExternalLinkage : GlobalValue::AvailableExternallyLinkage);
    F->setDSOLocal(true);
    S->Link.push_back(F);
    Tree.insert(Name);
    for (std::string &Callee : Calls) Queue.push_back({std::move(Callee), Root ? 100 : std::min(Limit, 100.0) * 0.7});
    return true;
}

bool Builder::importQueue() {
    // Adding a body can make more edges count, so calls that were too large get another chance.
    for (bool Progress = true; Progress;) {
        Progress = false;
        std::vector<Candidate> Now = std::move(Queue);
        std::vector<Candidate> Later;
        Queue.clear();
        for (Candidate &C : Now) {
            if (Tree.contains(C.Name) || Refused.contains(C.Name)) continue;
            bool Needed = StringRef(C.Name).starts_with(JN_RECORDED);
            double Limit = Needed || weightOf(C.Name) >= R.hot_weight ? R.inline_size : C.Limit;
            if (import(C.Name, false, Limit)) Progress = true;
            else if (!Refused.contains(C.Name)) Later.push_back(std::move(C));
        }
        for (Candidate &C : Later) Queue.push_back(std::move(C));
    }
    return link();
}

bool Builder::link() {
    std::vector<std::unique_ptr<Source>> Sources = std::move(Round);
    Round.clear();
    for (auto &S : Sources) {
        if (S->Link.empty()) continue;
        Error E = Mover->move(std::move(S->M), S->Link, [](GlobalValue &, IRMover::ValueAdder) {}, true);
        if (E) return fail("link: " + toString(std::move(E)));
    }
    for (Function &F : *Out) {
        if (F.isIntrinsic()) continue;
        F.setDSOLocal(true);
        if (F.isDeclaration()) continue;
        F.setComdat(nullptr);
        for (StringRef Name : {"target-cpu", "tune-cpu", "target-features", "patchable-function-entry"}) F.removeFnAttr(Name);
        F.addFnAttr("target-cpu", Cpu);
        F.addFnAttr("target-features", Features);
    }
    SmallVector<CallBase *, 16> Guarded;
    for (Function &F : *Out) {
        for (Instruction &I : instructions(F)) {
            auto *CB = dyn_cast<CallBase>(&I);
            Function *Callee = CB ? CB->getCalledFunction() : nullptr;
            if (Callee && !Callee->isDeclaration() && Callee->getName().starts_with(JN_RECORDED)) Guarded.push_back(CB);
        }
    }
    for (CallBase *CB : Guarded) {
        InlineFunctionInfo Inlined;
        InlineFunction(*CB, Inlined);
    }
    return true;
}

// ---------------------------------------------------------------- virtual calls

/** Offsets of the loads that lead from a class to the called function, first load first. */
bool dispatchPath(CallBase &CB, SmallVectorImpl<int64_t> &Offsets, const DataLayout &DL) {
    Value *V = CB.getCalledOperand()->stripPointerCasts();
    // Behind the classes of the recorded run comes the lookup for all others.
    if (auto *Guarded = dyn_cast<PHINode>(V)) {
        for (Value *In : Guarded->incoming_values()) if (isa<LoadInst>(In)) V = In;
    }
    while (auto *L = dyn_cast<LoadInst>(V)) {
        if (!L->getType()->isPointerTy() || Offsets.size() == 4) break;
        APInt Offset(DL.getIndexTypeSizeInBits(L->getPointerOperandType()), 0);
        V = L->getPointerOperand()->stripAndAccumulateConstantOffsets(DL, Offset, true);
        Offsets.push_back(Offset.getSExtValue());
    }
    std::reverse(Offsets.begin(), Offsets.end());
    return Offsets.size() >= 2;
}

/** Which: 0 = the guess was right, 1 = no guess matched. */
void Builder::countGuard(CallBase &Call, int Which) {
    if (!R.guards) return;
    Type *I32 = Type::getInt32Ty(Ctx);
    Type *Pair = ArrayType::get(I32, 2);
    GlobalVariable *G = Out->getGlobalVariable(JN_SYMBOL_GUARDS);
    if (!G) {
        G = new GlobalVariable(*Out, Pair, false, GlobalValue::ExternalLinkage, nullptr, JN_SYMBOL_GUARDS, nullptr,
                               GlobalValue::LocalExecTLSModel);
        G->setDSOLocal(true);
    }
    IRBuilder<> B(&Call);
    Value *Slot = B.CreateConstInBoundsGEP2_32(Pair, B.CreateThreadLocalAddress(G), 0, Which);
    B.CreateStore(B.CreateAdd(B.CreateLoad(I32, Slot), B.getInt32(1)), Slot);
}

int Builder::promote(CallBase &CB, ArrayRef<Target> Targets, uint64_t Total) {
    MDBuilder Meta(Ctx);
    uint64_t Scale = Total / UINT32_MAX + 1;
    SmallVector<CallBase *, 2> Guessed;
    for (const Target &T : Targets) {
        Function *G = Out->getFunction(T.Name);
        if (!G || G->isDeclaration() || CB.isMustTailCall() || !isLegalToPromote(CB, G)) continue;
        uint64_t Rest = Total > T.Count ? Total - T.Count : 0;
        CallBase &Direct = promoteCallWithIfThenElse(CB, G,
            Meta.createBranchWeights(static_cast<uint32_t>(T.Count / Scale), static_cast<uint32_t>(Rest / Scale) + 1));
        Direct.setMetadata(LLVMContext::MD_prof, nullptr);
        Direct.addFnAttr(Attribute::get(Ctx, "function-inline-threshold", utostr(R.inline_size * 6)));
        Promoted.insert(&Direct);
        Guessed.push_back(&Direct);
        Total = Rest;
    }
    if (Guessed.empty()) return 0;
    // A counter in front of the next guess would count its hits as misses, so counting comes last.
    for (CallBase *Direct : Guessed) countGuard(*Direct, 0);
    countGuard(CB, 1);
    Result.guards += Guessed.size();
    return static_cast<int>(Guessed.size());
}

/** The one or two functions that take nearly all calls of a site; none when more share them. */
void Builder::sampledTargets(Function &F, CallBase &CB, const StringSet<> &Direct, std::vector<Target> &Targets) {
    SmallVector<int64_t, 4> Path;
    if (!dispatchPath(CB, Path, Out->getDataLayout())) return;
    uint64_t Total = 0;
    for (size_t I = 0; I < R.edge_count; I++) {
        const JnEdge &E = R.edges[I];
        if ((Tree.contains(E.caller) || F.getName() == E.caller) && !Direct.contains(E.callee)) Total += E.weight;
    }
    if (Total < R.hot_weight) return;
    // Samples name the function that contained the call in the program: this one, or the one it was inlined into.
    for (bool Own : {true, false}) {
        Total = 0;
        Targets.clear();
        for (size_t I = 0; I < R.edge_count; I++) {
            const JnEdge &E = R.edges[I];
            if (Own ? F.getName() != E.caller : !Tree.contains(E.caller)) continue;
            if (Direct.contains(E.callee) || !Host->dispatches_to(E.callee, Path.data(), Path.size())) continue;
            Total += E.weight;
            auto Same = find_if(Targets, [&](const Target &T) { return T.Name == E.callee; });
            if (Same != Targets.end()) Same->Count += E.weight;
            else Targets.push_back({E.callee, E.weight});
        }
        if (Total >= R.hot_weight) break;
    }
    llvm::stable_sort(Targets, [](const Target &A, const Target &B) { return A.Count > B.Count; });
    if (Targets.size() > 2) Targets.resize(2);
    if (Total < R.hot_weight || Total == 0) return Targets.clear();
    if (Targets[0].Count * 10 >= Total * 9) Targets.resize(1);
    else if ((Targets[0].Count + Targets[1].Count) * 10 < Total * 9) return Targets.clear();
    Targets.push_back({"", Total});
}

int Builder::promoteSampled() {
    struct Site { CallBase *CB; std::vector<Target> Targets; uint64_t Total; };
    std::vector<Site> Sites;
    for (Function &F : *Out) {
        if (F.isDeclaration()) continue;
        StringSet<> Direct;
        SmallVector<CallBase *, 8> Virtual;
        for (Instruction &I : instructions(F)) {
            auto *CB = dyn_cast<CallBase>(&I);
            if (!CB) continue;
            Function *Callee = CB->getCalledFunction();
            if (Callee && !Promoted.contains(CB)) Direct.insert(Callee->getName());
            if (CB->isIndirectCall() && Decided.insert(CB).second) Virtual.push_back(CB);
        }
        for (CallBase *CB : Virtual) {
            Site S{CB, {}, 0};
            sampledTargets(F, *CB, Direct, S.Targets);
            if (S.Targets.empty()) continue;
            S.Total = S.Targets.back().Count;
            S.Targets.pop_back();
            Sites.push_back(std::move(S));
        }
    }
    bool Any = false;
    for (Site &S : Sites) {
        for (Target &T : S.Targets) Any |= import(T.Name, false, R.inline_size);
    }
    if (!Any || !importQueue()) return 0;
    int Count = 0;
    for (Site &S : Sites) Count += promote(*S.CB, S.Targets, S.Total);
    return Count;
}

// ---------------------------------------------------------------- counters

/** The same input always gives the same numbering, so counts fit the module they are applied to. */
void Builder::collectSites(std::vector<BasicBlock *> &Blocks, std::vector<CallBase *> &Sites) {
    for (Function &F : *Out) {
        if (F.isDeclaration()) continue;
        CriticalEdgeSplittingOptions Options;
        SplitAllCriticalEdges(F, Options.setMergeIdenticalEdges());
        for (BasicBlock &B : F) Blocks.push_back(&B);
        for (Instruction &I : instructions(F)) {
            auto *CB = dyn_cast<CallBase>(&I);
            if (CB && CB->isIndirectCall() && !CB->isMustTailCall()) Sites.push_back(CB);
        }
    }
}

void Builder::instrument() {
    std::vector<BasicBlock *> Blocks;
    std::vector<CallBase *> Sites;
    collectSites(Blocks, Sites);
    // Copies that are not inlined have to count as well.
    for (Function &F : *Out) if (F.hasAvailableExternallyLinkage()) F.setLinkage(GlobalValue::InternalLinkage);
    Type *I64 = Type::getInt64Ty(Ctx);
    PointerType *Ptr = PointerType::getUnqual(Ctx);
    auto *Counters = new GlobalVariable(*Out, ArrayType::get(I64, 0), false, GlobalValue::ExternalLinkage, nullptr,
                                        JN_SYMBOL_COUNTERS);
    Counters->setDSOLocal(true);
    auto Slot = [&](size_t Index) {
        return ConstantExpr::getInBoundsGetElementPtr(I64, Counters, ConstantInt::get(I64, Index));
    };
    for (size_t I = 0; I < Blocks.size(); I++) {
        BasicBlock::iterator At = Blocks[I]->getFirstInsertionPt();
        if (At == Blocks[I]->end()) continue;
        while (isa<AllocaInst>(&*At)) ++At;
        IRBuilder<> B(Blocks[I], At);
        B.CreateStore(B.CreateAdd(B.CreateLoad(I64, Slot(I)), B.getInt64(1)), Slot(I));
    }
    FunctionCallee Count = Out->getOrInsertFunction("jn_jit_count_target",
        FunctionType::get(Type::getVoidTy(Ctx), {Ptr, Ptr}, false));
    cast<Function>(Count.getCallee())->setCallingConv(CallingConv::PreserveMost);
    cast<Function>(Count.getCallee())->setDoesNotThrow();
    for (size_t I = 0; I < Sites.size(); I++) {
        IRBuilder<> B(Sites[I]);
        B.CreateCall(Count, {Slot(Blocks.size() + I * JN_SITE_WORDS), Sites[I]->getCalledOperand()})
            ->setCallingConv(CallingConv::PreserveMost);
    }
    Result.count_words = Blocks.size() + Sites.size() * JN_SITE_WORDS;
}

bool Builder::applyCounts() {
    std::vector<BasicBlock *> Blocks;
    std::vector<CallBase *> Sites;
    collectSites(Blocks, Sites);
    if (Blocks.size() + Sites.size() * JN_SITE_WORDS != R.count_words) return fail("the counters belong to other code");
    DenseMap<BasicBlock *, uint64_t> Count;
    for (size_t I = 0; I < Blocks.size(); I++) Count[Blocks[I]] = R.counts[I];

    InstrProfSummaryBuilder Summary(ProfileSummaryBuilder::DefaultCutoffs);
    for (Function &F : *Out) {
        if (F.isDeclaration()) continue;
        InstrProfRecord Record;
        for (BasicBlock &B : F) {
            Record.Counts.push_back(Count[&B]);
            Instruction *T = B.getTerminator();
            T->setMetadata(LLVMContext::MD_prof, nullptr);
            if (T->getNumSuccessors() < 2 || isa<CallBase>(T) || isa<IndirectBrInst>(T)) continue;
            uint64_t Top = 1;
            for (BasicBlock *Next : successors(T)) Top = std::max(Top, Count[Next]);
            uint64_t Scale = Top / UINT32_MAX + 1;
            SmallVector<uint32_t, 8> Weights;
            for (BasicBlock *Next : successors(T)) Weights.push_back(static_cast<uint32_t>(Count[Next] / Scale));
            if (Count[&B] > 0) setBranchWeights(*T, Weights, false);
        }
        F.setEntryCount(Record.Counts.empty() ? 0 : Record.Counts[0]);
        Summary.addRecord(Record);
    }
    Out->setProfileSummary(Summary.getSummary()->getMD(Ctx), ProfileSummary::PSK_Instr);

    struct Site { CallBase *CB; std::vector<Target> Targets; uint64_t Total; };
    std::vector<Site> Hot;
    for (size_t I = 0; I < Sites.size(); I++) {
        const uint64_t *Seen = R.counts + Blocks.size() + I * JN_SITE_WORDS;
        Site S{Sites[I], {}, Seen[2 * JN_SITE_TARGETS]};
        for (int T = 0; T < JN_SITE_TARGETS; T++) {
            const char *Name = Seen[2 * T] ? Host->function_name(Seen[2 * T]) : nullptr;
            S.Total += Seen[2 * T + 1];
            if (Name) S.Targets.push_back({Name, Seen[2 * T + 1]});
        }
        llvm::stable_sort(S.Targets, [](const Target &A, const Target &B) { return A.Count > B.Count; });
        size_t Keep = 0;
        while (Keep < 2 && Keep < S.Targets.size() && S.Total >= 64 && S.Targets[Keep].Count * 100 >= S.Total * 30
               && import(S.Targets[Keep].Name, false, R.inline_size)) Keep++;
        S.Targets.resize(Keep);
        if (Keep) Hot.push_back(std::move(S));
    }
    if (Hot.empty()) return true;
    if (!importQueue()) return false;
    for (Site &S : Hot) promote(*S.CB, S.Targets, S.Total);
    return true;
}

// ---------------------------------------------------------------- what is settled when the program runs

Constant *constantWord(Type *T, uint64_t Word) {
    if (T->isPointerTy()) return Word ? ConstantExpr::getIntToPtr(ConstantInt::get(Type::getInt64Ty(T->getContext()), Word), T)
                                      : Constant::getNullValue(T);
    if (T->isFloatTy() || T->isDoubleTy()) {
        return ConstantFP::get(T->getContext(), APFloat(T->getFltSemantics(), APInt(T->getScalarSizeInBits(), Word, false, true)));
    }
    return T->isIntegerTy() && T->getIntegerBitWidth() <= 64
        ? ConstantInt::get(T->getContext(), APInt(T->getIntegerBitWidth(), Word, false, true)) : nullptr;
}

Constant *Builder::constantOf(Instruction &I) {
    const DataLayout &DL = Out->getDataLayout();
    auto *L = dyn_cast<LoadInst>(&I);
    if (!L) return I.getType()->isVoidTy() ? nullptr : ConstantFoldInstruction(&I, DL);
    if (L->isVolatile()) return nullptr;
    uint64_t Size = DL.getTypeStoreSize(L->getType()), Word = 0;
    if (auto *G = dyn_cast<GlobalVariable>(L->getPointerOperand())) {
        auto F = Finals.find(G->getName().str());
        if (F == Finals.end() || Size > 8) return nullptr;
        if (F->second.Ready && !__atomic_load_n(reinterpret_cast<const int32_t *>(F->second.Ready), __ATOMIC_ACQUIRE)) return nullptr;
        memcpy(&Word, reinterpret_cast<const void *>(F->second.Address), Size);
        Constant *C = constantWord(L->getType(), Word);
        if (C && L->getType()->isPointerTy() && Word) Objects.insert(Word);
        return C;
    }
    APInt Offset(64, 0);
    auto *Base = dyn_cast<ConstantExpr>(L->getPointerOperand()->stripAndAccumulateConstantOffsets(DL, Offset, true));
    if (!Base || Base->getOpcode() != Instruction::IntToPtr) return nullptr;
    auto *Number = dyn_cast<ConstantInt>(Base->getOperand(0));
    if (!Number) return nullptr;
    uint64_t Address = Number->getZExtValue() + Offset.getZExtValue();
    auto Next = Objects.upper_bound(Address);
    if (Next == Objects.begin()) return nullptr;
    uint64_t Object = *std::prev(Next);
    return Host->object_word(Object, Address - Object, Size, &Word) ? constantWord(L->getType(), Word) : nullptr;
}

// Checks of initialized classes disappear, and so does all that final static fields decide.
void Builder::settle() {
    std::vector<Instruction *> Work;
    DenseSet<Instruction *> Waiting;
    auto Look = [&](User *U) {
        auto *I = dyn_cast<Instruction>(U);
        if (I && Waiting.insert(I).second) Work.push_back(I);
    };
    for (auto &F : Finals) {
        if (GlobalVariable *G = Out->getGlobalVariable(F.first, true)) for (User *U : G->users()) Look(U);
    }
    while (!Work.empty()) {
        Instruction *I = Work.back();
        Work.pop_back();
        Waiting.erase(I);
        Constant *C = constantOf(*I);
        if (!C) continue;
        for (User *U : I->users()) if (U != I) Look(U);
        I->replaceAllUsesWith(C);
        if (I->isTerminator() || (I->mayHaveSideEffects() && !isa<LoadInst>(I))) continue;
        Settled += isa<LoadInst>(I);
        I->eraseFromParent();
    }
}

// ---------------------------------------------------------------- code

void Builder::markHotCalls() {
    for (Function &F : *Out) {
        for (Instruction &I : instructions(F)) {
            auto *CB = dyn_cast<CallBase>(&I);
            Function *Callee = CB ? CB->getCalledFunction() : nullptr;
            if (!Callee || Callee->isDeclaration() || !Tree.contains(F.getName())) continue;
            if (weightOf(Callee->getName()) < R.hot_weight) continue;
            CB->addFnAttr(Attribute::get(Ctx, "function-inline-threshold", utostr(R.inline_size * 6)));
            HotCalls++;
        }
    }
}

/** Without anything to inline, guess or vectorize the new code would be the old one behind an extra jump. */
bool Builder::worthwhile() {
    if (Result.guards || HotCalls || R.counts || Settled) return true;
    Function *Root = Out->getFunction(R.root);
    SmallVector<std::pair<const BasicBlock *, const BasicBlock *>, 8> Loops;
    FindFunctionBackedges(*Root, Loops);
    if (!Loops.empty()) return true;
    if (!R.instrument) return false;
    return any_of(instructions(Root), [](Instruction &I) { return isa<CallBase>(I) && cast<CallBase>(I).isIndirectCall(); });
}

bool Builder::check() {
    for (GlobalVariable &G : Out->globals()) {
        if (G.isDeclaration() || G.getName().starts_with("llvm.")) continue;
        if (!G.isConstant() || !G.hasLocalLinkage()) return fail("the module would copy the variable " + G.getName());
    }
    std::string Broken;
    raw_string_ostream Text(Broken);
    if (verifyModule(*Out, &Text)) return fail("invalid module: " + Broken);
    return true;
}

void Builder::optimize() {
    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;
    PassBuilder PB(&TM);
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    OptimizationLevel Level = R.opt_level >= 3 ? OptimizationLevel::O3 : OptimizationLevel::O2;
    PB.buildThinLTODefaultPipeline(Level, nullptr).run(*Out, MAM);
}

bool Builder::emit() {
    SmallVector<char, 0> Buffer;
    raw_svector_ostream Stream(Buffer);
    legacy::PassManager PM;
    if (TM.addPassesToEmitFile(PM, Stream, nullptr, CodeGenFileType::ObjectFile, true)) return fail("no object writer");
    PM.run(*Out);
    if (!Diagnostic.empty()) return fail("code generation");
    Result.object = static_cast<char *>(malloc(Buffer.size()));
    if (!Result.object) return fail("out of memory");
    memcpy(Result.object, Buffer.data(), Buffer.size());
    Result.object_size = Buffer.size();
    return true;
}

bool Builder::run() {
    Tree.insert(R.root);
    if (!import(R.root, true, 0)) return fail(Reason);
    if (!importQueue()) return false;
    if (R.instrument) {
        markHotCalls();
        if (!worthwhile()) return fail("nothing to gain");
        instrument();
    } else if (R.counts) {
        if (!applyCounts()) return false;
    } else {
        // A promoted callee brings its own virtual calls.
        for (int Round = 0; Round < 3 && promoteSampled() > 0; Round++) {}
    }
    // Only now: counters and counts need the same code.
    if (R.settled) settle();
    if (!R.instrument) {
        markHotCalls();
        if (!worthwhile()) return fail("nothing to gain");
    }
    if (!check()) return false;
    std::string Names;
    for (Function &F : *Out) {
        if (F.isDeclaration()) continue;
        Result.functions++;
        Result.instructions += F.getInstructionCount();
        Names += F.getName();
        Names += '\0';
    }
    Result.bodies = static_cast<char *>(malloc(Names.size()));
    if (!Result.bodies) return fail("out of memory");
    memcpy(Result.bodies, Names.data(), Names.size());
    Result.bodies_size = Names.size();
    optimize();
    return emit();
}

int compile(const JnCompile *Request, JnCompiled *Result) {
    std::string Error;
    Triple Target("x86_64-pc-linux-gnu");
    const llvm::Target *T = TargetRegistry::lookupTarget(Target, Error);
    if (!T) {
        snprintf(Result->error, sizeof(Result->error), "%s", Error.c_str());
        return 0;
    }
    TargetOptions Options;
    std::unique_ptr<TargetMachine> TM(T->createTargetMachine(Target, Cpu, Features, Options, Reloc::Static,
        CodeModel::Small, Request->opt_level >= 3 ? CodeGenOptLevel::Aggressive : CodeGenOptLevel::Default));
    Builder B(*Request, *Result, *TM);
    if (B.run()) return 1;
    jn_llvm_free(Result);
    return 0;
}

}  // namespace

extern "C" {

extern void (*jnative_llvm_init_start[])(int, char **, char **) __attribute__((visibility("hidden")));
extern void (*jnative_llvm_init_end[])(int, char **, char **) __attribute__((visibility("hidden")));

int jn_llvm_start(const JnLlvmHost *H, size_t Limit) {
    static char Name[] = "jnative";
    char *Arguments[] = {Name, nullptr};
    for (auto Init = jnative_llvm_init_start; Init < jnative_llvm_init_end; Init++) (*Init)(1, Arguments, nullptr);
    Host = H;
    CacheLimit = Limit;
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
    LLVMInitializeX86AsmParser();
    install_fatal_error_handler(failed);
    install_bad_alloc_error_handler(failed);
    // The code generator flags of the build; pointers must stay visible to the stack scan.
    const char *Flags[] = {"jnative", "-disable-lsr", "-enable-implicit-null-checks", "-disable-basic-aa"};
    std::string Ignored;
    raw_string_ostream Errors(Ignored);
    if (!cl::ParseCommandLineOptions(4, Flags, "", &Errors)) return 0;
    Cpu = sys::getHostCPUName().str();
    for (auto &F : sys::getHostCPUFeatures()) {
        if (!Features.empty()) Features += ',';
        Features += (F.second ? "+" : "-") + F.first().str();
    }
    return 1;
}

const char *jn_llvm_cpu(void) {
    static std::string Text = Cpu + ' ' + Features;
    return Text.c_str();
}

void jn_llvm_list_functions(uint32_t Unit, void (*Found)(const char *, uint32_t)) {
    std::shared_ptr<Raw> Data = unitData(Unit);
    if (!Data) return;
    LLVMContext Ctx;
    auto M = getLazyBitcodeModule(MemoryBufferRef(Data->Data, "unit"), Ctx, true, true);
    if (!M) {
        consumeError(M.takeError());
        return;
    }
    for (Function &F : **M) {
        if (F.isMaterializable() && !F.hasLocalLinkage() && !F.isInterposable()) Found(F.getName().str().c_str(), Unit);
    }
}

int jn_llvm_compile(const JnCompile *Request, JnCompiled *Result) {
    memset(Result, 0, sizeof(*Result));
    jmp_buf Here;
    if (Broken || setjmp(Here)) {
        Abandon = nullptr;
        snprintf(Result->error, sizeof(Result->error), "%s", Fatal[0] ? Fatal : "LLVM failed earlier");
        return -1;
    }
    Abandon = &Here;
    int Ok = compile(Request, Result);
    Abandon = nullptr;
    return Ok;
}

void jn_llvm_free(JnCompiled *Result) {
    free(Result->object);
    free(Result->bodies);
    Result->object = Result->bodies = nullptr;
}

}  // extern "C"
