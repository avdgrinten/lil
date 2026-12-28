#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t GpuAddr;
struct LilGpu;

typedef enum LilError {
	LIL_SUCCESS,
	LIL_TIMEOUT,
	LIL_INVALID_PLL,
	LIL_NO_RESOURCES,
	LIL_UNSUPPORTED,
	// Too many operations are pending; the caller can try again once one of them is done.
	LIL_BUSY,
	// The queue was banned, so that the operation did not happen or was aborted.
	LIL_BANNED,
	// The GT does not work anymore. It may still access the memory of the operation.
	LIL_GT_FAILED,
} LilError;

typedef enum LilConnectorType { HDMI, LVDS, DISPLAYPORT, EDP } LilConnectorType;

typedef struct LilModeInfo {
	/* pixel clock in KHz */
	uint32_t clock;
	int vactive;
	int vsyncStart;
	int vsyncEnd;
	int vtotal;
	int hactive;
	int hsyncStart;
	int hsyncEnd;
	int htotal;
	int bpc;
	int bpp;
	int hsyncPolarity;
	int vsyncPolarity;
	uint16_t horizontalMm;
	uint16_t verticalMm;
} LilModeInfo;

/*
 * Note: intel gpus only have one valid (connector, encoder, crtc)
 */

enum LilDdiId {
	DDI_A,
	DDI_B,
	DDI_C,
	DDI_D,
	DDI_E,
};

typedef enum LilPlaneType {
	PRIMARY,
	CURSOR,
	SPRITE,
} LilPlaneType;

// generic plane
typedef struct LilPlane {
	LilPlaneType type;
	GpuAddr surface_address;
	bool enabled;
	uint32_t pipe_id;
	uint32_t pixel_format;

	bool (*update_surface)(
	    struct LilGpu *gpu, struct LilPlane *plane, GpuAddr surface_address, GpuAddr line_stride
	);
	uint32_t *(*get_formats)(struct LilGpu *gpu, size_t *num);
	// Whether the plane still scans out the surface it had before the last update_surface().
	// NULL if the GPU cannot tell; updates then take effect within a frame.
	bool (*update_pending)(struct LilGpu *gpu, struct LilPlane *plane);
} LilPlane;

struct LilConnector;

typedef enum LilTranscoder {
	TRANSCODER_A,
	TRANSCODER_B,
	TRANSCODER_C,
	TRANSCODER_EDP,
	INVALID_TRANSCODER,
} LilTranscoder;

typedef enum LilPllId {
	INVALID_PLL = 0,
	LCPLL1 = 1,
	LCPLL2 = 2,
	WRPLL1 = 3,
	WRPLL2 = 4,
} LilPllId;

typedef struct LilCrtc {
	LilModeInfo current_mode;
	struct LilConnector *connector;

	LilTranscoder transcoder;

	uint32_t pipe_id;

	uint32_t num_planes;
	LilPlane *planes;

	void (*shutdown)(struct LilGpu *gpu, struct LilCrtc *crtc);
	LilError (*commit_modeset)(struct LilGpu *gpu, struct LilCrtc *crtc);

	LilPllId pll_id;
} LilCrtc;

typedef struct LilEncoderEdp {
	uint8_t backlight_control_method_type;
	uint8_t backlight_inverter_type;
	uint8_t backlight_inverter_polarity;
	uint16_t pwm_inv_freq;
	uint32_t initial_brightness;
	uint8_t min_brightness;
	uint16_t pwm_on_to_backlight_enable;

	uint8_t edp_vswing_preemph;
	bool edp_iboost;
	bool edp_port_reversal;
	bool ssc_bits;
	bool edp_downspread;
	bool edp_fast_link_training;
	bool edp_fast_link_training_supported;
	uint8_t edp_fast_link_rate;
	uint8_t edp_fast_link_lanes;
	uint8_t edp_max_link_rate;
	uint8_t edp_max_lanes;
	uint8_t edp_lane_count;
	uint8_t edp_dpcd_rev;
	int edp_color_depth;
	uint8_t edp_balance_leg_val;

	bool edp_vbios_hotplug_support;
	bool edp_full_link_params_provided;

	uint32_t t1_t3;
	uint32_t t8;
	uint32_t t9;
	uint32_t t10;
	uint32_t t11_12;

	bool t3_optimization;
	bool dynamic_cdclk_supported;

	uint16_t supported_link_rates[8];
	size_t supported_link_rates_len;
} LilEncoderEdp;

typedef struct LilEncoderDp {
	bool vbios_hotplug_support;
	uint8_t ddc_pin;
	uint8_t aux_ch;
	uint8_t onboard_redriver_emph_vswing;
	uint8_t dp_max_link_rate;
	uint8_t dp_lane_count;
	bool support_tps3_pattern;
	bool support_enhanced_frame_caps;
} LilEncoderDp;

typedef struct LilEncoderHdmi {
	uint8_t ddc_pin;
	uint8_t aux_ch;
	uint8_t iboost_level;
	uint8_t hdmi_level_shift;
	bool iboost;
} LilEncoderHdmi;

typedef struct LilEncoder {
	union {
		LilEncoderEdp edp;
		LilEncoderDp dp;
		LilEncoderHdmi hdmi;
	};
} LilEncoder;

typedef struct LilConnectorInfo {
	uint32_t num_modes;
	LilModeInfo *modes;
} LilConnectorInfo;

typedef struct LilMinMax {
	int min, max;
} LilMinMax;

typedef struct LilLimit {
	int dot_limit;
	int slow, fast;
} LilLimit;

typedef struct PllLilLimits {
	LilMinMax dot, vco, n, m, m1, m2, p, p1;
	LilLimit p2;
} PllLilLimits;

enum LilAuxChannel {
	AUX_CH_A,
	AUX_CH_B,
	AUX_CH_C,
	AUX_CH_D,
	AUX_CH_E,
	AUX_CH_F,
	AUX_CH_G,
	AUX_CH_H,
	AUX_CH_I,
};

typedef struct LilConnector {
	bool (*is_connected)(struct LilGpu *gpu, struct LilConnector *connector);
	LilConnectorInfo (*get_connector_info)(struct LilGpu *gpu, struct LilConnector *connector);
	void (*set_state)(struct LilGpu *gpu, struct LilConnector *connector, uint32_t state);
	uint32_t (*get_state)(struct LilGpu *gpu, struct LilConnector *connector);

	uint32_t id;
	LilConnectorType type;

	PllLilLimits limits;

	LilCrtc *crtc;
	LilEncoder *encoder;

	bool on_pch;

	// this field is changed by lil_process_interrupt
	// indicates whether vertical sync/blank is happening for this connector.
	bool vsync;
	bool vblank;

	enum LilDdiId ddi_id;
	enum LilAuxChannel aux_ch;
} LilConnector;

typedef enum LilInterruptEnableMask {
	VBLANK_A,
	VSYNC_A,
	VBLANK_B,
	VSYNC_B,
	VBLANK_C,
	VSYNC_C
} LilInterruptEnableMask;

// The engines of the GT that lil sets up: the render engine and the copy engines BCS0 and BCS8. The
// GuC knows the latter as the first and the second copy engine.
typedef enum LilEngine {
	LIL_ENGINE_RENDER,
	LIL_ENGINE_COPY0,
	LIL_ENGINE_COPY8,
	LIL_NUM_ENGINES
} LilEngine;

// Called once when an operation is done, whether it worked or not.
typedef struct LilCallback {
	void (*fn)(void *data, LilError status);
	void *data;
} LilCallback;

// A piece of memory that is contiguous for the GPU, with the address at which the GPU sees it.
typedef struct LilDmaRun {
	uint64_t address;
	uint64_t size;
} LilDmaRun;

// Memory that the user of lil provides.
typedef struct LilMemory {
	void *cpu;
	const LilDmaRun *runs;
	size_t num_runs;
} LilMemory;

#define LIL_NUM_DSS_MASKS 3

// What drivers in userspace need to know about the main GT.
typedef struct LilGtInfo {
	// The version of the graphics IP, such as 30.01.
	uint16_t ip_major;
	uint16_t ip_minor;
	uint16_t ip_revision;
	// How often the timestamps of the engines count per second.
	uint32_t timestamp_frequency;
	// Whether the firmware has reserved memory for the metadata of compressed memory.
	bool compression;
	// A bit per dual subslice (DSS, Xe core) that can render, and per one that can compute.
	uint32_t geometry_dss[LIL_NUM_DSS_MASKS];
	uint32_t compute_dss[LIL_NUM_DSS_MASKS];
	// A bit per execution unit of each DSS.
	uint32_t eus_per_dss;
	// A bit per L3 bank, 32 for each node.
	uint64_t l3_banks;
} LilGtInfo;

// The clocks of an engine. Those of the engine itself count in ticks of its timestamps.
typedef struct LilEngineClocks {
	uint64_t timestamp;
	// For how long the engine has executed its current context, since that was created.
	uint64_t context_runtime;
	// The time of lil_get_time_ns() right before the timestamp was read, and how long that took.
	uint64_t cpu_time;
	uint64_t cpu_duration;
} LilEngineClocks;

// What follows lets the engines execute jobs. None of these functions sleeps, except for load().
// See lil_create_work() for LilWq.
//
// Operations that take time have a callback. If the function returns an error, nothing has started
// and the callback is not called. Otherwise it is called exactly once, on the LilWq of the object,
// but never before the function returns. It may call lil again, but must not sleep.
//
// All calls for an object have to be made on its LilWq or be serialized with it in another way,
// unless a function says otherwise.

typedef struct LilWq LilWq;
// The GT as a whole.
typedef struct LilGt LilGt;
// An address space of the engines.
typedef struct LilVm LilVm;
// Executes jobs one after the other on an engine.
typedef struct LilQueue LilQueue;

// How much memory gt_create() needs, in bytes.
typedef struct LilGtMemorySizes {
	size_t coherent;
	size_t fault_queues;
	// What each queue needs, by the LilEngine.
	size_t context[LIL_NUM_ENGINES];
	// How many page tables have to be added before start().
	size_t page_tables;
} LilGtMemorySizes;

typedef struct LilGtOptions {
	// The memory that memory_sizes() asks for. It is in use from load() on, also if that fails, and
	// is never given back. Both are zeroed and consist of pages of 4 KiB; the first one is coherent
	// for the CPU and the GPU, and the second one is not cached by the CPU and contiguous.
	LilMemory coherent;
	LilMemory fault_queues;
	// The contents of LilGpu::guc_firmware, which have to stay valid until load() returns.
	const void *firmware;
	size_t firmware_size;
	// The address of a page to which unused entries of the GTT point.
	uint64_t scratch_page;
	// Called at most once, if the GT stops working after start() was successful.
	LilCallback failed;
} LilGtOptions;

typedef enum LilBindKind {
	// Maps memory of a buffer ...
	LIL_BIND_MEMORY,
	// ... or null pages, which read as zeros and ignore writes. Both replace what was mapped.
	LIL_BIND_NULL,
	// Unmaps a range ...
	LIL_UNBIND,
	// ... or everything that belongs to a buffer.
	LIL_UNBIND_BUFFER,
} LilBindKind;

// A change of an address space. Addresses and sizes are multiples of 4 KiB.
typedef struct LilBindOp {
	LilBindKind kind;
	uint64_t address;
	uint64_t size;
	// The memory, whose size is that of the range. The array has to stay valid until the operation
	// is done.
	const LilDmaRun *runs;
	size_t num_runs;
	// Tells buffers apart; lil does not use it as a pointer.
	const void *buffer;
	// Selects how the engines access the memory, as Linux's xe driver programs the PAT.
	uint8_t pat_index;
	bool writable;
	// Only for LIL_BIND_MEMORY: called once the engines do not access the memory through this
	// mapping anymore, also if that is because the GT has failed.
	LilCallback released;
} LilBindOp;

typedef struct LilVmOptions {
	// Lets the engines access everything that is not mapped as if there were null pages.
	bool scratch_pages;
} LilVmOptions;

typedef enum LilQueuePriority {
	LIL_PRIORITY_LOW,
	LIL_PRIORITY_NORMAL,
} LilQueuePriority;

typedef struct LilQueueOptions {
	LilEngine engine;
	// Has to outlive the queue.
	LilVm *vm;
	LilQueuePriority priority;
	// Turns off an optimization that needs more flushes in batches. Only for the render engine.
	bool disable_state_cache_perf_fix;
	// Zeroed and coherent, with the size that memory_sizes() tells. The queue uses it until it is
	// destroyed. The array of runs is only used by queue_create().
	LilMemory context;
} LilQueueOptions;

typedef struct LilJob {
	// The address of the commands.
	uint64_t batch;
	// If has_fence is set, the job writes fence_value to fence_address, which is a multiple of 8,
	// once the batch is done.
	bool has_fence;
	uint64_t fence_address;
	uint64_t fence_value;
} LilJob;

typedef struct LilGtFunctions {
	// What drivers in userspace need to know. Can be called right after lil_init_gpu().
	void (*info)(struct LilGpu *gpu, LilGtInfo *info);

	// Checks the firmware and tells how much memory the GT needs.
	LilError (*memory_sizes)(
	    struct LilGpu *gpu, const void *firmware, size_t size, LilGtMemorySizes *sizes
	);
	LilError (*create)(struct LilGpu *gpu, LilWq *wq, const LilGtOptions *options, LilGt **gt);
	// Loads the firmware. This sleeps, for seconds if it fails, so that it must not be called on a
	// LilWq. If it fails, the GT cannot be used.
	LilError (*load)(LilGt *gt);
	// The table that describes the GPU. Constant once load() returns.
	const void *(*hwconfig)(LilGt *gt, size_t *size);
	// The version of the firmware's interface for submitting jobs: major, minor and patch.
	void (*submission_version)(LilGt *gt, uint8_t version[3]);
	// Makes the GT ready for everything below, once it can raise interrupts. This needs page
	// tables.
	void (*start)(LilGt *gt, LilCallback done);

	// To be called whenever the GPU raises its interrupt, but not twice at the same time. Can be
	// called from an interrupt handler. The GPU does not raise another one before
	// rearm_interrupt(), which is also needed for the first one.
	void (*handle_interrupt)(LilGt *gt);
	void (*rearm_interrupt)(LilGt *gt);

	// The result is valid once the operation is done.
	LilError (*engine_clocks)(
	    LilGt *gt, LilEngine engine, LilEngineClocks *result, LilCallback done
	);
	// Clears the metadata of compressed memory, which belongs to physical memory: before that, it
	// is what earlier users of the memory have left. The array has to stay valid until this is
	// done.
	LilError (*clear_metadata)(LilGt *gt, const LilDmaRun *runs, size_t num_runs, LilCallback done);

	// Page tables. All address spaces share them, and lil never gives them back. Functions that
	// need more than there are fail with LIL_NO_RESOURCES, before they have changed anything. These
	// three functions can be called from anywhere.
	//
	// Returns how many tables vm_bind() needs at most. vm_create() needs up to 3.
	size_t (*tables_for)(const LilBindOp *ops, size_t count);
	// The memory is zeroed, write-combined and aligned to 4 KiB, which is the size of a table.
	LilError (*add_tables)(LilGt *gt, const LilMemory *memory);
	size_t (*used_tables)(LilGt *gt);

	LilError (*vm_create)(LilGt *gt, LilWq *wq, const LilVmOptions *options, LilVm **vm);
	// Applies the operations in order. Jobs that are submitted once this is done use the result.
	// The array has to stay valid until then. Later calls take effect after earlier ones.
	LilError (*vm_bind)(LilVm *vm, const LilBindOp *ops, size_t count, LilCallback done);
	// Unmaps everything. The vm must not be used anymore.
	void (*vm_destroy)(LilVm *vm, LilCallback done);

	LilError (*queue_create)(
	    LilGt *gt, LilWq *wq, const LilQueueOptions *options, LilQueue **queue
	);
	// Lets the engine execute the job after all earlier ones. Fails with LIL_BUSY if too many jobs
	// are pending. A queue that is banned still accepts jobs, but they fail. The callbacks are
	// called in the order of the jobs.
	LilError (*queue_submit)(LilQueue *queue, const LilJob *job, LilCallback done);
	// Aborts all jobs. lil also does this on its own if a job does something wrong.
	void (*queue_ban)(LilQueue *queue);
	// Can be called from anywhere. True before the first job fails for that reason.
	bool (*queue_is_banned)(LilQueue *queue);
	// Aborts all jobs that are not done, and calls their callbacks before done. The queue must not
	// be used anymore. The memory of the context can be used again afterwards, unless the GT has
	// failed.
	void (*queue_destroy)(LilQueue *queue, LilCallback done);
} LilGtFunctions;

typedef struct LilGpu {
	uint32_t max_connectors;
	uint32_t num_connectors;
	LilConnector *connectors;

	uintptr_t gpio_start;
	uintptr_t mmio_start;
	// The GTT aperture, or 0 on GPUs without one (from Meteor Lake on), whose buffers are accessed
	// through their own memory instead.
	uintptr_t vram;
	uintptr_t gtt_address;
	size_t gtt_size;
	size_t stolen_memory_pages;
	// The display engine does not snoop the CPU caches, so a buffer has to be flushed from them
	// before it is scanned out and whenever its contents change while it is.
	bool scanout_needs_flush;

	void (*enable_display_interrupt)(struct LilGpu *gpu, uint32_t enable_mask);
	void (*process_interrupt)(struct LilGpu *gpu);

	void (*vmem_clear)(struct LilGpu *gpu);
	// pat_index (0 to 3) selects how accesses through the mapping are cached, as Linux's xe driver
	// programs the PAT: 2 is coherent with the CPU's caches and 3 is uncached, as for scanout. GPUs
	// before Panther Lake ignore it.
	void (*vmem_map)(struct LilGpu *gpu, uint64_t host, GpuAddr gpu_addr, uint8_t pat_index);

	// Checks whether the count CRTCs can have their modes at the same time, with every other CRTC
	// disabled, without changing the hardware; modes[i] is the mode of crtcs[i]. NULL if the GPU
	// does not check modesets, in which case commit_modeset() is the first to fail.
	LilError (*check_modeset)(
	    struct LilGpu *gpu, size_t count, struct LilCrtc *const *crtcs, const LilModeInfo *modes
	);

	// The file with the firmware that the GT needs, by its path in linux-firmware. Both are NULL if
	// lil cannot use the GT; the GPU can only be used for the display then.
	const char *guc_firmware;
	const LilGtFunctions *gt_functions;

	void *dev;
} LilGpu;

/*
 * Fills out all the structures relating to the gpu
 *
 * The general modesetting procedure consists of the following:
 * - initialize the gpu
 * - set current_mode in the crtc you want to modeset
 * - allocate memory for the planes that are going to be used
 * - set the surface_address for the planes
 * - call commit_modeset
 */
bool lil_init_gpu(LilGpu **ret, void *pci_device, uint16_t pch_id);

#ifdef __cplusplus
}
#endif
