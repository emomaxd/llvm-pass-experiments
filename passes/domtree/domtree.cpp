// Dominator Tree
//
// Block A "dominates" block B if every possible path from the function entry
// to B goes through A first. Example: in an if/else, the block before the
// branch dominates both branches, and the merge block after them.
//
// The "immediate dominator" (idom) of B is the closest dominator — the last
// block you must pass through before reaching B. These idom relationships
// form a tree rooted at the entry block.
//
// Why it matters: LICM, SSA construction, loop detection, register allocation
// and most other compiler analyses depend on the dominator tree.
//
// Algorithm: Cooper et al. "A Simple, Fast Dominance Algorithm" (SPE 2001).
// Process blocks in reverse post-order (entry first). For each block, find
// the deepest common ancestor in the partial tree among its predecessors.
// Two passes suffice for typical (reducible) control flow.
//
// Usage:
//   opt -load-pass-plugin=build/passes/domtree/DomTreePass.so \
//       -passes="function(domtree)" input.ll -disable-output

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

static SmallVector<BasicBlock *, 32> computeRPO(Function &F) {
    SmallVector<BasicBlock *, 32> po;
    SmallPtrSet<BasicBlock *, 32> visited;

    std::function<void(BasicBlock *)> dfs = [&](BasicBlock *bb) {
        if (!visited.insert(bb).second)
            return;
        for (BasicBlock *succ : successors(bb))
            dfs(succ);
        po.push_back(bb);
    };

    dfs(&F.getEntryBlock());
    std::reverse(po.begin(), po.end());
    return po;
}

// Walk up the partial idom tree until we hit a block with a known RPO number.
// This is the path-compression step that makes the algorithm fast.
static int intersect(int a, int b,
                     const DenseMap<BasicBlock *, int> &rpoNum,
                     SmallVectorImpl<int> &idom) {
    while (a != b) {
        while (a > b) a = idom[a];
        while (b > a) b = idom[b];
    }
    return a;
}

struct DomTreePass : public PassInfoMixin<DomTreePass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
        auto rpo = computeRPO(F);
        int n = rpo.size();

        DenseMap<BasicBlock *, int> rpoNum;
        for (int i = 0; i < n; i++)
            rpoNum[rpo[i]] = i;

        SmallVector<int, 32> idom(n, -1);
        idom[0] = 0;

        bool changed = true;
        while (changed) {
            changed = false;
            // Skip entry (i=0), process in RPO order.
            for (int i = 1; i < n; i++) {
                BasicBlock *bb = rpo[i];
                int newIdom = -1;

                for (BasicBlock *pred : predecessors(bb)) {
                    auto it = rpoNum.find(pred);
                    if (it == rpoNum.end())
                        continue;
                    int p = it->second;
                    if (idom[p] == -1)
                        continue; // not yet processed
                    newIdom = (newIdom == -1) ? p
                                              : intersect(newIdom, p, rpoNum, idom);
                }

                if (newIdom != -1 && idom[i] != newIdom) {
                    idom[i] = newIdom;
                    changed = true;
                }
            }
        }

        // Print the tree.
        errs() << "=== domtree: " << F.getName() << " ===\n";
        for (int i = 0; i < n; i++) {
            errs() << "  " << rpo[i]->getName();
            if (i == 0)
                errs() << " [entry]";
            else
                errs() << " -> idom: " << rpo[idom[i]]->getName();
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
        .PluginName = "DomTree pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "domtree") {
                        FPM.addPass(DomTreePass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
