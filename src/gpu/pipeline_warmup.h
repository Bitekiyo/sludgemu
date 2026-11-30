// The pipeline warm-up: before the title starts, the desktop compute pipelines of the pipeline book
// (gpu/pipeline_book.h) that the driver doesn't have cached yet are made in helper processes
// (gpu/warm_pool.h), so that the title's dispatches don't wait minutes for the driver on a cold cache.
//
// What counts as cached is what the helpers made for the current driver: the warm log records them per
// driver fingerprint (the shader cache generation, the adapter's model, the driver version, this
// executable's path), so a driver update makes them all again, while a run on the same driver makes
// only what the book gained since (pipelines the title's process makes count as made too: the warm log
// stays open for the run).
// Pipelines dispatched before come first, then the longest the driver took over. A helper that fails,
// crashes or hangs (silent for three minutes) on a pipeline puts it on the bad list: never tried again
// for this driver. Nothing here stops the title from starting: failures are logged and the title starts.
//
// Progress shows in a small window of ours ("<title> - preparing shaders 123/890"), from a second into the
// warm-up on (quick ones show nothing); closing it quits, as closing the title's window would.

#pragma once

#include "common/types.h"

// Runs the warm-up (creating the desktop device and opening the shader cache first, as the title would
// on its first D3D12 call). Returns once it is done.
void pipeline_warmup_run(const wchar_t* display_name, const wchar_t* exe_path);
