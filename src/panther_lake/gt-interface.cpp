#include <lil/imports.h>

#include "src/gpu.hpp"
#include "src/panther_lake/gt-interface.hpp"
#include "src/panther_lake/gt-object.hpp"
#include "src/panther_lake/ptl.hpp"

using namespace ptl::gt;

namespace {

LilError create_queue(LilGt *gt, LilWq *wq, const LilQueueOptions *options, LilQueue **queue) {
	// BCS8 is only for lil itself.
	if ((options->engine != LIL_ENGINE_RENDER && options->engine != LIL_ENGINE_COPY0)
	    || (options->engine != LIL_ENGINE_RENDER && options->disable_state_cache_perf_fix)
	    || !options->vm)
		return LIL_UNSUPPORTED;
	return LilQueue::create(
	    gt,
	    wq,
	    {
	        .engine = static_cast<regs::Engine>(options->engine),
	        .address_space = options->vm->for_context(),
	        .priority =
	            options->priority == LIL_PRIORITY_LOW ? QueuePriority::Low : QueuePriority::Normal,
	        .disable_state_cache_perf_fix = options->disable_state_cache_perf_fix,
	        .memory = options->context,
	    },
	    queue
	);
}

LilError submit(LilQueue *queue, const LilJob *job, LilCallback done) {
	Job internal{.batch = job->batch, .final_write{}};
	if (job->has_fence) {
		if (job->fence_address % sizeof(uint64_t))
			return LIL_UNSUPPORTED;
		internal.final_write = {.address = job->fence_address, .value = job->fence_value};
	}
	return queue->submit(internal, done);
}

constexpr LilGtFunctions gt_functions = {
    .info = [](LilGpu *gpu, LilGtInfo *result) { *result = info(GtGpu::from(gpu)); },
    .memory_sizes = [](
                        LilGpu *, const void *firmware, size_t size, LilGtMemorySizes *sizes
                    ) { return LilGt::memory_sizes(firmware, size, sizes); },
    .create = [](
                  LilGpu *gpu, LilWq *wq, const LilGtOptions *options, LilGt **gt
              ) { return LilGt::create(GtGpu::from(gpu), wq, *options, gt); },
    .load = [](LilGt *gt) { return gt->load(); },
    .hwconfig = [](LilGt *gt, size_t *size) -> const void * {
	    *size = gt->hwconfig().size();
	    return gt->hwconfig().data();
    },
    .submission_version =
        [](LilGt *gt, uint8_t version[3]) {
	        const auto &v = gt->submission_version();
	        version[0] = v.major;
	        version[1] = v.minor;
	        version[2] = v.patch;
        },
    .start = [](LilGt *gt, LilCallback done) { gt->start(done); },
    .handle_interrupt = [](LilGt *gt) { gt->handle_interrupt(); },
    .rearm_interrupt = [](LilGt *gt) { gt->rearm_interrupt(); },
    .engine_clocks = [](
                         LilGt *gt, LilEngine engine, LilEngineClocks *result, LilCallback done
                     ) { return gt->read_clocks(engine, result, done); },
    .clear_metadata = [](
                          LilGt *gt, const LilDmaRun *runs, size_t num_runs, LilCallback done
                      ) { return gt->clear_metadata(runs, num_runs, done); },
    .tables_for = LilVm::tables_for,
    .add_tables = [](LilGt *gt, const LilMemory *memory) { return gt->page_tables().add(*memory); },
    .used_tables = [](LilGt *gt) { return gt->page_tables().num_used(); },
    .vm_create = [](
                     LilGt *gt, LilWq *wq, const LilVmOptions *options, LilVm **vm
                 ) { return LilVm::create(gt, wq, options->scratch_pages, vm); },
    .vm_bind = [](
                   LilVm *vm, const LilBindOp *ops, size_t count, LilCallback done
               ) { return vm->bind(ops, count, done); },
    .vm_destroy = [](LilVm *vm, LilCallback done) { vm->destroy(done); },
    .queue_create = create_queue,
    .queue_submit = submit,
    .queue_ban = [](LilQueue *queue) { queue->ban(); },
    .queue_is_banned = [](LilQueue *queue) { return queue->is_banned(); },
    .queue_destroy = [](LilQueue *queue, LilCallback done) { queue->destroy(done); },
};

} // namespace

const LilGtFunctions &ptl::gt::functions() { return gt_functions; }
