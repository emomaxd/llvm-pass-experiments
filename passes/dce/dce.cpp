// Dead Code Elimination (DCE)
//
// An instruction is "dead" if its result is never used in a way that affects
// the program's output. We can safely delete it.
//
// How it works — two phases:
//
//   Phase 1 — Mark: start from instructions that definitely matter
//   ("critical"): stores, function calls, branches, returns. Then walk
//   backwards through def-use chains — if instruction I is needed, then
//   everything I reads is also needed. Mark everything reachable.
//
//   Phase 2 — Sweep: delete everything not marked.
//
// Example — both instructions below get deleted:
//   %a = add %x, %y    <- result never feeds into anything critical
//   %b = mul %a, 2     <- no uses at all
//
// The "replace with undef before erasing" handles cases where two dead
// instructions reference each other — without it, erasing one would leave
// a dangling reference in the other.
//
// Usage:
//   opt -load-pass-plugin=build/passes/dce/DCEPass.so \
//       -passes="function(dce-simple)" input.ll -o out.ll

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

#include <queue>

using namespace llvm;

namespace {

static bool isCritical(Instruction &I) {
    if (I.isTerminator()) return true;
    if (I.mayHaveSideEffects()) return true;
    if (isa<CallBase>(&I)) return true;
    return false;
}

struct DCEPass : public PassInfoMixin<DCEPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
        SmallPtrSet<Instruction *, 32> marked;
        std::queue<Instruction *> worklist;

        for (BasicBlock &B : F)
            for (Instruction &I : B)
                if (isCritical(I)) {
                    marked.insert(&I);
                    worklist.push(&I);
                }

        // Walk def-use backwards: if we need I, we need everything I uses.
        while (!worklist.empty()) {
            Instruction *I = worklist.front(); worklist.pop();
            for (Use &U : I->operands()) {
                auto *op = dyn_cast<Instruction>(U.get());
                if (op && op->getFunction() == &F && marked.insert(op).second)
                    worklist.push(op);
            }
        }

        SmallVector<Instruction *, 16> dead;
        for (BasicBlock &B : F)
            for (Instruction &I : B)
                if (!marked.count(&I))
                    dead.push_back(&I);

        for (Instruction *I : dead) {
            if (!I->getType()->isVoidTy())
                I->replaceAllUsesWith(UndefValue::get(I->getType()));
            I->eraseFromParent();
        }

        if (!dead.empty())
            errs() << "dce: " << F.getName() << ": removed " << dead.size() << "\n";

        return dead.empty() ? PreservedAnalyses::all() : PreservedAnalyses::none();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "DCE pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "dce-simple") {
                        FPM.addPass(DCEPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
