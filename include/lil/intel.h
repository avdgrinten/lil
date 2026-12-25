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

#define LIL_GUC_RING_OFFSET 4096

// Memory that the GuC accesses, zeroed and mapped at address in the GTT.
typedef struct LilGucBuffer {
	void *data;
	GpuAddr address;
	size_t size;
} LilGucBuffer;

// The buffers that the GuC needs. They are in use from guc_load() on, also if that fails. The
// addresses are from 8 MiB to 0xFEE00000, the only part of the GTT that the GuC can access.
typedef struct LilGucBuffers {
	// Mapped with PAT index 2: the contents of the firmware file ...
	LilGucBuffer firmware;
	// ... the data structures that lil passes to the firmware ...
	LilGucBuffer ads;
	// ... what the firmware logs ...
	LilGucBuffer log;
	// ... the hwconfig table, a description of the GPU that its drivers in userspace need ...
	LilGucBuffer hwconfig;
	// ... and the messages to and from the GuC, which it handles once guc_load() returns. Each
	// buffer starts with a descriptor (Linux: xe/abi/guc_communication_ctb_abi.h, struct
	// guc_ct_buffer_desc); the ring follows at LIL_GUC_RING_OFFSET and takes the rest.
	LilGucBuffer requests;
	LilGucBuffer responses;
	// The status page of each LilEngine, mapped with PAT index 2 as well.
	LilGucBuffer engine_status[LIL_NUM_ENGINES];
	// The queues of page faults. They are mapped with PAT index 3, not cached by the CPU, and
	// contiguous for the GPU's DMA, starting at fault_queues_dma.
	LilGucBuffer fault_queues;
	uint64_t fault_queues_dma;

	// Set by guc_buffer_sizes(), for each LilEngine: the size of the image of a context, which
	// starts with a status page of its own, and the offset in ads of the image from which the GuC
	// restores contexts after a reset of the engine. The engine has to save that image first, so
	// guc_load() leaves it empty. The copy engines share one.
	size_t context_size[LIL_NUM_ENGINES];
	size_t default_context_offset[LIL_NUM_ENGINES];
	// Set by guc_buffer_sizes(): the version of the firmware's interface for submitting jobs,
	// which is not that of the firmware itself.
	uint8_t submission_major;
	uint8_t submission_minor;
	uint8_t submission_patch;
} LilGucBuffers;

#define LIL_MAX_CONTEXT_REGISTERS 8

// A register of which each context of the render engine has its own value. The driver sets it from
// within the context.
typedef struct LilContextRegister {
	uint32_t address;
	// The bits to change, and what to change them to.
	uint32_t mask;
	uint32_t value;
	// Whether the upper half of a write selects the bits of the lower half that change. Otherwise,
	// the other bits have to be read before.
	bool masked;
	// Whether the register has several instances. A write goes to all of them, but a read has to
	// select one that exists, such as this one.
	bool replicated;
	uint8_t group;
	uint8_t instance;
} LilContextRegister;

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

// The clocks of an engine, in ticks of its timestamps.
typedef struct LilEngineClocks {
	uint64_t timestamp;
	// For how long the engine has executed its current context, since that was created.
	uint64_t context_runtime;
} LilEngineClocks;

// The frequencies of the GT in MHz.
typedef struct LilGtFrequencies {
	unsigned actual;
	unsigned requested;
	unsigned lowest;
	unsigned highest;
} LilGtFrequencies;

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

	// The file with the GuC's firmware, by its path in linux-firmware. NULL, as the functions
	// below, if lil cannot load it; the GPU can only be used for the display then.
	const char *guc_firmware;
	// Checks the contents of that file and sets the size of each buffer for guc_load().
	LilError (*guc_buffer_sizes)(const void *firmware, size_t size, LilGucBuffers *buffers);
	// Loads and starts the GuC, and returns the size of the hwconfig table in hwconfig_size. This
	// may take seconds if it fails.
	LilError (*guc_load)(struct LilGpu *gpu, const LilGucBuffers *buffers, size_t *hwconfig_size);
	// Lists the registers that the first context has to set, from which the others are copied:
	// workarounds and tuning. Returns their number, up to LIL_MAX_CONTEXT_REGISTERS.
	size_t (*context_registers)(struct LilGpu *gpu, LilContextRegister *registers);
	// Logs the state of a GuC or of engines that do not work after guc_load(), and lowers the
	// frequency of the GT, which guc_load() leaves at the highest one.
	void (*guc_abandon)(struct LilGpu *gpu);
	void (*gt_frequencies)(struct LilGpu *gpu, LilGtFrequencies *frequencies);
	void (*gt_info)(struct LilGpu *gpu, LilGtInfo *info);
	// Returns false if the GT does not wake up.
	bool (*engine_clocks)(struct LilGpu *gpu, LilEngine engine, LilEngineClocks *clocks);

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
