// Natural Loop Detection
//
// A "loop" in compiler terms needs a single entry point — the "header".
// We find loops by looking for "back edges": a CFG edge from block N to
// block H where H dominates N (i.e., every path to N passed through H first).
// That edge creates a cycle, and H is the header of the loop.
//
// Once we have a back edge N→H, the loop body is every block that can
// reach N without going through H. We find that with a backward BFS from N.
//
// Example — a simple for-loop compiles to:
//   entry → loop_header → loop_body → loop_header  (back edge: loop_body→loop_header)
//                       ↓
//                      exit
//
// Nesting: loop A is inside loop B when A's header is in B's body.
// Depth 1 = outermost loop.
//
// Usage:
//   opt -load-pass-plugin=build/passes/loops/LoopDetectPass.so \
//       -passes="function(loop-detect)" input.ll -disable-output

#include "llvm/IR/CFG.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

using namespace llvm;

namespace {

struct Loop {
    BasicBlock *header;
    SmallPtrSet<BasicBlock *, 16> body; // includes header
    int depth = 1;
};

// Backward BFS from tail, stopping at header, to compute loop body.
static SmallPtrSet<BasicBlock *, 16>
loopBody(BasicBlock *header, BasicBlock *tail) {
    SmallPtrSet<BasicBlock *, 16> body;
    body.insert(header);
    if (header == tail) return body;

    SmallVector<BasicBlock *, 8> worklist = {tail};
    body.insert(tail);
    while (!worklist.empty()) {
        BasicBlock *bb = worklist.pop_back_val();
        for (BasicBlock *pred : predecessors(bb)) {
            if (body.insert(pred).second && pred != header)
                worklist.push_back(pred);
        }
    }
    return body;
}

struct LoopDetectPass : public PassInfoMixin<LoopDetectPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
        auto &DT = AM.getResult<DominatorTreeAnalysis>(F);

        // Find all back edges and build natural loops.
        std::unordered_map<BasicBlock *, Loop> loops; // keyed by header
        for (BasicBlock &B : F) {
            for (BasicBlock *succ : successors(&B)) {
                if (DT.dominates(succ, &B)) { // succ is header, B is tail
                    auto &L = loops[succ];
                    L.header = succ;
                    auto body = loopBody(succ, &B);
                    L.body.insert(body.begin(), body.end());
                }
            }
        }

        // Compute nesting depth: A is inside B if A.header ∈ B.body and A≠B.
        for (auto &[h, L] : loops) {
            for (auto &[h2, L2] : loops) {
                if (h != h2 && L2.body.count(h))
                    L.depth++;
            }
        }

        errs() << "=== loops: " << F.getName() << " (" << loops.size() << " loops) ===\n";
        for (auto &[h, L] : loops) {
            errs() << "  header=" << h->getName() << " depth=" << L.depth << " body=[";
            for (BasicBlock *bb : L.body) errs() << bb->getName() << " ";
            errs() << "]\n";
        }

        return PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "LoopDetect pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "loop-detect") {
                        FPM.addPass(LoopDetectPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
