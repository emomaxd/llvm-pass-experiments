// Copy Propagation — SSA edition.
//
// In SSA there are no explicit register copies, but equivalent "copy-like"
// instructions appear as:
//
//   1. Phi nodes where all incoming values are the same (including self-loops).
//      %a = phi [%x, pred1], [%x, pred2]  →  replace %a with %x everywhere.
//      %a = phi [%a, loop], [%x, entry]   →  self-ref counts as "same as %x".
//
//   2. Identity casts: bitcast %x to T where typeof(%x) == T.
//
//   3. No-op arithmetic:
//        add/sub/or/xor/shl/shr  %x, 0  →  %x
//        mul/udiv/sdiv            %x, 1  →  %x
//        and                      %x, -1 →  %x
//
// We iterate to fixpoint because eliminating one phi may expose another whose
// incoming values become uniform only after the substitution.
//
// Usage:
//   opt -load-pass-plugin=passes/copy-prop/CopyPropPass.so \
//       -passes="function(copy-prop)" input.ll -o out.ll

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

static Value *simplifyNoop(BinaryOperator *bo) {
    auto *c = dyn_cast<ConstantInt>(bo->getOperand(1));
    if (!c) return nullptr;
    switch (bo->getOpcode()) {
    case Instruction::Add: case Instruction::Sub:
    case Instruction::Or:  case Instruction::Xor:
    case Instruction::Shl: case Instruction::LShr: case Instruction::AShr:
        if (c->isZero()) return bo->getOperand(0);
        break;
    case Instruction::Mul: case Instruction::UDiv: case Instruction::SDiv:
        if (c->isOne()) return bo->getOperand(0);
        break;
    case Instruction::And:
        if (c->isMinusOne()) return bo->getOperand(0);
        break;
    default: break;
    }
    return nullptr;
}

// All non-undef, non-self incoming values are identical → return that value.
static Value *phiUniq(PHINode *phi) {
    Value *uniq = nullptr;
    for (Value *v : phi->incoming_values()) {
        if (isa<UndefValue>(v) || v == phi) continue;
        if (!uniq) { uniq = v; continue; }
        if (uniq != v) return nullptr;
    }
    return uniq;
}

struct CopyPropPass : public PassInfoMixin<CopyPropPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
        unsigned total = 0;
        bool changed = true;
        while (changed) {
            changed = false;
            for (BasicBlock &B : F) {
                for (Instruction &I : make_early_inc_range(B)) {
                    Value *repl = nullptr;
                    if (auto *phi = dyn_cast<PHINode>(&I))
                        repl = phiUniq(phi);
                    else if (auto *bc = dyn_cast<BitCastInst>(&I)) {
                        if (bc->getSrcTy() == bc->getDestTy())
                            repl = bc->getOperand(0);
                    } else if (auto *bo = dyn_cast<BinaryOperator>(&I))
                        repl = simplifyNoop(bo);

                    if (!repl || repl == &I) continue;
                    I.replaceAllUsesWith(repl);
                    I.eraseFromParent();
                    changed = true;
                    total++;
                }
            }
        }
        if (total)
            errs() << "copy-prop: " << F.getName() << ": propagated " << total << "\n";
        return total ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "CopyProp pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "copy-prop") {
                        FPM.addPass(CopyPropPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
