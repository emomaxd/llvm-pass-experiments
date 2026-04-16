// Wave Divergence Analysis
//
// On a GPU, a "wavefront" (or warp on NVIDIA) is a group of 64 threads (GCN)
// or 32 threads (RDNA/NVIDIA) that execute the same instruction simultaneously.
// Each thread has its own register file — but there are two kinds of registers:
//
//   SGPR (scalar): one value shared across all 64 threads in the wave.
//                  Cheap — 1 register slot.
//   VGPR (vector): one value per thread, 64 copies in the wave.
//                  Expensive — 64 register slots.
//
// A value is UNIFORM if all threads hold the same value → can use SGPR.
// A value is DIVERGENT if threads may hold different values → needs VGPR.
//
// Where divergence comes from:
//
//   1. Data: thread ID is the root source. Anything computed from it is
//      divergent. tid → tid+1 → tid*4 → addr → load_result → ...
//
//   2. Control: if a branch condition is divergent, different threads take
//      different paths. The value chosen by the merge phi at the end of that
//      branch is divergent — different threads picked different incoming values.
//
// The analysis propagates divergence forward through the def-use graph.
// Seeds (thread ID sources) are detected by function name patterns.
// In a real GPU backend they'd be architecture intrinsics like
// llvm.amdgcn.workitem.id.x.
//
// Usage:
//   opt -load-pass-plugin=build/passes/wave-divergence/WaveDivPass.so \
//       -passes="function(wave-div)" input.ll -disable-output

#include "../common/divergence.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

struct WaveDivPass : public PassInfoMixin<WaveDivPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
        auto &PDT = AM.getResult<PostDominatorTreeAnalysis>(F);
        auto div = computeDivergence(F, PDT);

        unsigned nDiv = 0, nUnif = 0;
        errs() << "=== wave-div: " << F.getName() << " ===\n";
        for (BasicBlock &B : F) {
            for (Instruction &I : B) {
                if (I.getType()->isVoidTy()) continue;
                bool d = div.count(&I);
                errs() << "  " << (d ? "DIV  " : "UNIF ") << I.getName() << "\n";
                d ? nDiv++ : nUnif++;
            }
        }
        for (Argument &A : F.args()) {
            bool d = div.count(&A);
            errs() << "  " << (d ? "DIV  " : "UNIF ") << "arg:" << A.getName() << "\n";
        }
        errs() << "  → " << nDiv << " divergent, " << nUnif << " uniform\n";

        return PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "WaveDiv pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "wave-div") {
                        FPM.addPass(WaveDivPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
