// Liveness Analysis
//
// A value is "live" at a program point if it will be used again in the future.
// Knowing which values are live at each point is fundamental for register
// allocation: if two values are live at the same point, they need different
// registers.
//
// For each basic block we compute:
//   live_in[B]  — values alive when we enter B
//   live_out[B] — values alive when we leave B
//
// The equations:
//   live_out[B] = union of live_in of all B's successors
//   live_in[B]  = things used in B before being defined
//                 + things live on exit that B doesn't define
//
// We solve these equations by iterating until nothing changes (fixpoint).
// The iteration goes backwards (exit → entry) because liveness flows
// backwards: a use makes something live going backwards toward its definition.
//
// Phi note: a phi's operand is "used" at the end of the predecessor block
// that supplies it, not inside the phi's own block.
//
// Usage:
//   opt -load-pass-plugin=build/passes/liveness/LivenessPass.so \
//       -passes="function(liveness)" input.ll -disable-output

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

using ValSet = SmallPtrSet<Value *, 16>;

static bool isTracked(Value *v) {
    return isa<Instruction>(v) || isa<Argument>(v);
}

// Insert all elements of src into dst, return true if dst grew.
static bool unionInto(ValSet &dst, const ValSet &src) {
    bool changed = false;
    for (Value *v : src)
        changed |= dst.insert(v).second;
    return changed;
}

struct LivenessPass : public PassInfoMixin<LivenessPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
        // phi-edge uses: for each predecessor, which values does it need to
        // supply (i.e., which phi operands come from it)?
        DenseMap<BasicBlock *, ValSet> phiUse;
        for (BasicBlock &B : F) {
            for (Instruction &I : B) {
                auto *phi = dyn_cast<PHINode>(&I);
                if (!phi) break;
                for (unsigned i = 0; i < phi->getNumIncomingValues(); i++) {
                    Value *v = phi->getIncomingValue(i);
                    if (isTracked(v))
                        phiUse[phi->getIncomingBlock(i)].insert(v);
                }
            }
        }

        DenseMap<BasicBlock *, ValSet> liveIn, liveOut;

        // Seed worklist with all blocks in reverse order (process exits first).
        SmallVector<BasicBlock *, 32> worklist;
        SmallPtrSet<BasicBlock *, 32> inWorklist;
        for (BasicBlock &B : F) {
            worklist.push_back(&B);
            inWorklist.insert(&B);
        }

        while (!worklist.empty()) {
            BasicBlock *B = worklist.pop_back_val();
            inWorklist.erase(B);

            // live_out[B] = ∪ live_in[S] ∪ phiUse[B]
            ValSet newOut = phiUse[B];
            for (BasicBlock *S : successors(B))
                unionInto(newOut, liveIn[S]);

            // live_in[B]: start from live_out, walk block bottom-up.
            ValSet newIn = newOut;
            for (auto ii = B->rbegin(); ii != B->rend(); ++ii) {
                Instruction &I = *ii;
                if (isa<PHINode>(&I)) break;
                newIn.erase(&I); // kill def
                for (Use &U : I.operands())
                    if (isTracked(U.get())) newIn.insert(U.get());
            }

            // If live_in changed, predecessors may need updating.
            bool changed = (newIn.size() != liveIn[B].size());
            if (!changed)
                for (Value *v : newIn)
                    if (!liveIn[B].count(v)) { changed = true; break; }

            if (changed) {
                liveIn[B]  = std::move(newIn);
                liveOut[B] = std::move(newOut);
                for (BasicBlock *P : predecessors(B))
                    if (inWorklist.insert(P).second)
                        worklist.push_back(P);
            }
        }

        errs() << "=== liveness: " << F.getName() << " ===\n";
        for (BasicBlock &B : F) {
            errs() << B.getName() << ":\n  in:  ";
            for (Value *v : liveIn[&B])  errs() << v->getName() << " ";
            errs() << "\n  out: ";
            for (Value *v : liveOut[&B]) errs() << v->getName() << " ";
            errs() << "\n";
        }

        return PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "Liveness pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "liveness") {
                        FPM.addPass(LivenessPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
