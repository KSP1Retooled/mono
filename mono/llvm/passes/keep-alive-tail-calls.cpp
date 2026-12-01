#include "keep-alive-tail-calls.hpp"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>

using namespace llvm;

namespace mono {

namespace {

bool
is_fake_use (const Instruction &at)
{
	const auto *call = dyn_cast<CallInst> (&at);

	return call != nullptr && call->getIntrinsicID () == Intrinsic::fake_use;
}

} // namespace

PreservedAnalyses
KeepAliveTailCallsPass::run (Function &f, FunctionAnalysisManager &)
{
	SmallVector<CallInst *, 8> tail_calls;
	SmallPtrSet<const BasicBlock *, 8> reaches_fake_use;
	SmallVector<const BasicBlock *, 8> worklist;

	for (Instruction &at : instructions (f)) {
		if (is_fake_use (at)) {
			if (reaches_fake_use.insert (at.getParent ()).second)
				worklist.push_back (at.getParent ());
		} else if (auto *call = dyn_cast<CallInst> (&at);
		           call != nullptr && call->getTailCallKind () == CallInst::TCK_Tail) {
			tail_calls.push_back (call);
		}
	}

	if (worklist.empty () || tail_calls.empty ())
		return PreservedAnalyses::all ();

	while (!worklist.empty ()) {
		const BasicBlock *block = worklist.pop_back_val ();

		for (const BasicBlock *pred : predecessors (block))
			if (reaches_fake_use.insert (pred).second)
				worklist.push_back (pred);
	}

	bool changed = false;

	for (CallInst *call : tail_calls) {
		const BasicBlock *block = call->getParent ();
		bool needed_after = false;

		for (const Instruction *at = call->getNextNode (); at != nullptr && !needed_after;
		     at = at->getNextNode ())
			needed_after = is_fake_use (*at);
		for (const BasicBlock *succ : successors (block))
			needed_after = needed_after || reaches_fake_use.contains (succ);

		if (needed_after) {
			call->setTailCallKind (CallInst::TCK_None);
			changed = true;
		}
	}

	if (!changed)
		return PreservedAnalyses::all ();

	PreservedAnalyses preserved;

	preserved.preserveSet<CFGAnalyses> ();
	return preserved;
}

} // namespace mono
