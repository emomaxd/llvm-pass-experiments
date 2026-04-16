// VGPR Pressure Analysis (GCN/RDNA)
//
// On GCN/RDNA, every divergent value that's alive at a given point in the
// code needs one VGPR per lane — that's 64 physical registers for one logical
// value on wave64. The peak number of simultaneously live divergent values is
// the "VGPR pressure".
//
// Why pressure matters — each CU (compute unit) has 256 VGPRs per SIMD unit.
// Those 256 slots are shared between all active wavefronts. More VGPRs per
// wave = fewer waves fit = less latency hiding:
//
//   VGPRs used │ Max waves/SIMD │ Note
//   ───────────┼────────────────┼──────────────────────
//       ≤ 24   │      10        │ full occupancy
//       ≤ 32   │       8        │
//       ≤ 64   │       4        │ decent
//       ≤128   │       2        │ poor latency hiding
//       ≤256   │       1        │ no latency hiding at all
//
// This pass:
//   1. Runs divergence analysis to identify which values are vector (VGPR).
//   2. Runs liveness on those values to find how many are alive at each point.
//   3. Reports the peak and the resulting occupancy estimate.
//
// This is the same metric ACO tracks to decide when to split live ranges
// or spill. It's a static estimate — actual VGPR count comes from regalloc.
//
// Usage:
//   opt -load-pass-plugin=build/passes/vgpr-pressure/VGPRPressPass.so \
//       -passes="function(vgpr-pressure)" input.ll -disable-output

#include "../common/divergence.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"

#include <functional>

using namespace llvm;

namespace {

using VSet = SmallPtrSet<Value *, 16>;

static SmallVector<BasicBlock *, 32> rpo(Function &F) {
    SmallVector<BasicBlock *, 32> order;
    SmallPtrSet<BasicBlock *, 32> vis;
    std::function<void(BasicBlock *)> dfs = [&](BasicBlock *bb) {
        if (!vis.insert(bb).second) return;
        for (BasicBlock *s : successors(bb)) dfs(s);
        order.push_back(bb);
    };
    dfs(&F.getEntryBlock());
    std::reverse(order.begin(), order.end());
    return order;
}

static int gcnOccupancy(int vgprs) {
    if (vgprs == 0) return 10;
    return std::min(10, 256 / vgprs);
}

struct VGPRPressPass : public PassInfoMixin<VGPRPressPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
        auto &PDT = AM.getResult<PostDominatorTreeAnalysis>(F);
        auto div = computeDivergence(F, PDT);

        auto blocks = rpo(F);

        // Liveness of divergent values (backward dataflow).
        // phi-edge handling: phi operand from pred P is counted as live-out of P.
        DenseMap<BasicBlock *, VSet> phiUse;
        for (BasicBlock &B : F) {
            for (Instruction &I : B) {
                auto *phi = dyn_cast<PHINode>(&I);
                if (!phi) break;
                if (!div.count(phi)) continue;
                for (unsigned i = 0; i < phi->getNumIncomingValues(); i++) {
                    Value *v = phi->getIncomingValue(i);
                    if (div.count(v))
                        phiUse[phi->getIncomingBlock(i)].insert(v);
                }
            }
        }

        DenseMap<BasicBlock *, VSet> liveIn, liveOut;
        bool changed = true;
        while (changed) {
            changed = false;
            for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
                BasicBlock *B = *it;
                VSet newOut = phiUse[B];
                for (BasicBlock *S : successors(B))
                    newOut.insert(liveIn[S].begin(), liveIn[S].end());

                VSet newIn = newOut;
                for (auto ii = B->rbegin(); ii != B->rend(); ++ii) {
                    Instruction &I = *ii;
                    if (isa<PHINode>(&I)) break;
                    if (div.count(&I)) newIn.erase(&I);
                    for (Use &U : I.operands())
                        if (div.count(U.get()))
                            newIn.insert(U.get());
                }

                if (newIn != liveIn[B] || newOut != liveOut[B]) {
                    liveIn[B] = std::move(newIn);
                    liveOut[B] = std::move(newOut);
                    changed = true;
                }
            }
        }

        // Compute peak pressure at each instruction.
        int peak = 0;
        BasicBlock *peakBlock = nullptr;
        Instruction *peakInst = nullptr;

        for (BasicBlock *B : blocks) {
            VSet live = liveOut[B];
            for (auto ii = B->rbegin(); ii != B->rend(); ++ii) {
                Instruction &I = *ii;
                if (isa<PHINode>(&I)) break;
                if (div.count(&I)) live.erase(&I);
                for (Use &U : I.operands())
                    if (div.count(U.get())) live.insert(U.get());
                int p = (int)live.size();
                if (p > peak) { peak = p; peakBlock = B; peakInst = &I; }
            }
        }

        int occ = gcnOccupancy(peak);
        errs() << "=== vgpr-pressure: " << F.getName() << " ===\n"
               << "  peak pressure : " << peak << " VGPRs\n"
               << "  GCN occupancy : " << occ << "/10 waves"
               << " (" << (occ * 10) << "%)\n";
        if (peak > 64)
            errs() << "  WARNING: > 64 VGPRs → ≤4 waves, limited latency hiding\n";
        if (peakInst)
            errs() << "  pressure peak at: " << peakInst->getName()
                   << " in " << peakBlock->getName() << "\n";

        return PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "VGPRPress pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "vgpr-pressure") {
                        FPM.addPass(VGPRPressPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
