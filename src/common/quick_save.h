#pragma once

struct X86Context;

// Quick save and load (docs/quick_save.md): the quick_save and quick_load keys (F5, F9) in a mission save the whole
// machine or put it back (the SDK's app/snapshot.h), one slot kept in memory and in quicksave\MOHF.qsv beside the exe.
namespace quicksave {

// game thread, the entry of the gameplay frame (0xA8230) before it runs; site is the hook function that calls this,
// the place every save and load happens
void Frame(X86Context& ctx, const void* site);
// render thread, inside the ImGui frame: what the last key did, for a moment at the top of the picture
void Ui();

}  // namespace quicksave
