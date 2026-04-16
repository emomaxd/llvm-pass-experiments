// Common Subexpression Elimination (CSE)
//
// If the same computation appears more than once and the result would be
// identical, compute it once and reuse it. Example:
//   %a = add %x, %y      <- first occurrence, keep it
//   ... some code ...
//   %b = add %x, %y      <- same inputs, same op → replace %b with %a
//
// "Same" means: identical opcode + identical operands (by SSA value identity).
//
// How it works:
//   Walk the dominator tree depth-first. Maintain a table of expressions
//   seen so far. When entering a block, check each instruction against the
//   table — if it's already there, replace it with the earlier result.
//   When leaving a block, remove the entries we added (they're no longer
//   "visible" to sibling subtrees — only dominating values can be reused).
//
// "Pure" = no side effects: arithmetic, casts, GEPs, non-volatile loads.
// Stores and calls are skipped — reordering those changes behavior.
//
// Usage:
//   opt -load-pass-plugin=build/passes/cse/CSEPass.so \
//       -passes="function(cse-simple)" input.ll -o out.ll

#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

using namespace llvm;

namespace {

static bool isPure(Instruction &I) {
    if (I.isTerminator() || isa<PHINode>(&I) || isa<CallBase>(&I)) return false;
    if (I.mayHaveSideEffects()) return false;
    if (auto *ld = dyn_cast<LoadInst>(&I)) return !ld->isVolatile();
    return true;
}

struct ExprKey {
    unsigned opcode;
    SmallVector<Value *, 4> ops;
    bool operator==(const ExprKey &o) const {
        return opcode == o.opcode && ops == o.ops;
    }
};

struct ExprHash {
    size_t operator()(const ExprKey &k) const {
        size_t h = k.opcode * 2654435761ULL;
        for (Value *v : k.ops)
            h ^= (size_t)v * 2246822519ULL + 0x9e3779b9 + (h << 6) + (h >> 2);
        return h;
    }
};

// DenseMap requires a known-empty sentinel; our key uses opcode=0 as empty,
// so we stay with std::unordered_map here (DenseMap needs trivial keys).
// Everything else uses LLVM containers.
using ScopeMap = std::unordered_map<ExprKey, Value *, ExprHash>;

static ExprKey makeKey(Instruction &I) {
    ExprKey k;
    k.opcode = I.getOpcode();
    for (Use &U : I.operands()) k.ops.push_back(U.get());
    return k;
}

struct CSEPass : public PassInfoMixin<CSEPass> {
    unsigned replaced = 0;

    void visit(DomTreeNode *node, ScopeMap &table,
               SmallVectorImpl<Instruction *> &dead) {
        BasicBlock *B = node->getBlock();

        // Undo log for this block: (key, value_we_inserted).
        SmallVector<std::pair<ExprKey, Value *>, 8> undo;

        for (Instruction &I : *B) {
            if (!isPure(I)) continue;
            ExprKey k = makeKey(I);
            auto it = table.find(k);
            if (it != table.end()) {
                I.replaceAllUsesWith(it->second);
                dead.push_back(&I);
                replaced++;
            } else {
                table[k] = &I;
                undo.push_back({k, &I});
            }
        }

        for (auto *child : node->children())
            visit(child, table, dead);

        // Pop scope: only erase entries we actually inserted.
        for (auto &[k, v] : undo) {
            auto it = table.find(k);
            if (it != table.end() && it->second == v)
                table.erase(it);
        }
    }

    PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
        auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
        ScopeMap table;
        SmallVector<Instruction *, 16> dead;
        replaced = 0;

        visit(DT.getRootNode(), table, dead);

        for (Instruction *I : dead) I->eraseFromParent();

        if (replaced)
            errs() << "cse: " << F.getName() << ": eliminated " << replaced << "\n";

        return replaced ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "CSE pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "cse-simple") {
                        FPM.addPass(CSEPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
