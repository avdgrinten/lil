#pragma once

#include <array>
#include <stddef.h>
#include <stdint.h>

// The interface of the GuC's firmware: the layout of its file, of the memory that it shares with
// the driver, and its messages. All addresses are GTT addresses.
//
// Linux: drivers/gpu/drm/xe/xe_guc_fwif.h and drivers/gpu/drm/xe/abi/ (cited per type)

namespace ptl::guc {

// The header of the firmware file. The code follows it, and then the signature. Sizes with the
// suffix _dw are in units of 32 bits. Linux: abi/uc_fw_abi.h, struct uc_css_header
struct FirmwareHeader {
	uint32_t module_type;
	// Without the code, but with the signature, modulus and exponent.
	uint32_t header_size_dw;
	uint32_t header_version;
	uint32_t reserved0;
	uint32_t module_vendor;
	uint32_t date;
	// With everything.
	uint32_t size_dw;
	uint32_t signature_size_dw;
	uint32_t modulus_size_dw;
	uint32_t exponent_size_dw;
	uint32_t time;
	uint32_t reserved1[5];
	uint32_t release_version;
	uint32_t submission_version;
	uint32_t reserved2[11];
	uint32_t header_info;
	uint32_t private_data_size;
	uint32_t code_info;
};
static_assert(sizeof(FirmwareHeader) == 128);

#pragma mark - Parameters

// The parameters of the firmware, which it reads from GUC_SOFT_SCRATCH, from the second one on.
// Linux: xe_guc_fwif.h, GUC_CTL_*
struct Parameters {
	uint32_t log = 0;
	uint32_t workarounds = 0;
	uint32_t features = 0;
	uint32_t debug = 0;
	uint32_t ads = 0;
	uint32_t device_id = 0;
	uint32_t reserved[8]{};
};
static_assert(sizeof(Parameters) == 14 * 4);

namespace log_flags {
inline constexpr uint32_t valid = 1u << 0;
inline constexpr uint32_t notify_on_half_full = 1u << 1;
// The size of the state captures counts units of 1 MiB rather than 4 KiB.
inline constexpr uint32_t capture_in_mib = 1u << 2;
// The sizes of the buffers in units, less 1.
inline constexpr unsigned crash_dump_shift = 4;
inline constexpr unsigned events_shift = 6;
inline constexpr unsigned capture_shift = 10;
} // namespace log_flags

namespace feature_flags {
// Frequency control.
inline constexpr uint32_t slpc = 1u << 2;
inline constexpr uint32_t lite_restore = 1u << 4;
} // namespace feature_flags

namespace debug_flags {
// Only logs what is always logged.
inline constexpr uint32_t log_disabled = 1u << 6;
} // namespace debug_flags

#pragma mark - Additional data structures (ADS)

// Linux: abi/guc_scheduler_abi.h
inline constexpr size_t max_engine_classes = 16;
inline constexpr size_t max_engine_instances = 32;
inline constexpr size_t render_class = 0;
inline constexpr size_t copy_class = 3;

// Linux: abi/guc_capture_abi.h, struct guc_mmio_reg
struct SavedRegister {
	uint32_t address;
	uint32_t value;
	uint32_t flags;
	uint32_t mask;
};
static_assert(sizeof(SavedRegister) == 16);

namespace saved_register_flags {
inline constexpr uint32_t masked = 1u << 0;
inline constexpr uint32_t needs_steering = 1u << 1;
inline constexpr unsigned group_shift = 12;
inline constexpr unsigned instance_shift = 20;
} // namespace saved_register_flags

// Linux: abi/guc_capture_abi.h, struct guc_mmio_reg_set
struct SavedRegisterList {
	uint32_t address;
	uint16_t count;
	uint16_t reserved;
};
static_assert(sizeof(SavedRegisterList) == 8);

template <typename T>
using PerEngineClass = std::array<T, max_engine_classes>;

template <typename T>
using PerEngine = PerEngineClass<std::array<T, max_engine_instances>>;

// Whom a list of registers to capture is for: the only driver, or that of a virtual function.
// Linux: abi/guc_capture_abi.h, GUC_CAPTURE_LIST_INDEX_MAX
inline constexpr size_t num_capture_owners = 2;
// Render and compute engines count as one class here. Linux: abi/guc_capture_abi.h,
// GUC_CAPTURE_LIST_CLASS_MAX
inline constexpr size_t num_capture_classes = 6;

// Linux: xe_guc_fwif.h, struct guc_ads
struct AdsHeader {
	// What the GuC restores after it has reset an engine.
	PerEngine<SavedRegisterList> saved_registers;
	uint32_t reserved0;
	uint32_t policies;
	uint32_t system_info;
	uint32_t reserved1;
	uint32_t control_data;
	// The context image that the GuC restores after it has reset an engine.
	PerEngineClass<uint32_t> default_contexts;
	PerEngineClass<uint32_t> engine_state_sizes;
	uint32_t private_data;
	uint32_t fault_queues;
	// The registers that the GuC logs before it resets an engine.
	std::array<PerEngineClass<uint32_t>, num_capture_owners> capture_instance;
	std::array<PerEngineClass<uint32_t>, num_capture_owners> capture_class;
	std::array<uint32_t, num_capture_owners> capture_global;
	uint32_t workarounds_low;
	uint32_t workarounds_high;
	uint32_t workarounds_size;
	uint32_t reserved2[11];
};
static_assert(sizeof(AdsHeader) == 4096 + 4 * (5 + 2 * 16 + 2 + 4 * 16 + 2 + 3 + 11));

// Linux: xe_guc_fwif.h, struct guc_policies
struct Policies {
	PerEngineClass<uint32_t> submission_queue_depth;
	uint32_t dpc_promote_time_us;
	uint32_t is_valid;
	uint32_t max_work_items;
	uint32_t flags;
	uint32_t reserved[4];
};

// Linux: xe_guc_fwif.h, struct guc_gt_system_info
struct SystemInfo {
	// The hardware instance of each logical one, or max_engine_instances.
	PerEngine<uint8_t> instances;
	PerEngineClass<uint32_t> enabled_engines;
	uint32_t generic[2];
	uint32_t doorbells_per_sqidi;
	uint32_t generic_reserved[13];
};
static_assert(sizeof(SystemInfo) == 512 + 64 + 64);

// Linux: xe_guc_fwif.h, struct guc_engine_usage_record
struct EngineUsage {
	uint32_t context;
	uint32_t last_switch;
	uint32_t reserved0;
	uint32_t total_runtime;
	uint32_t reserved1[4];
};

// Linux: xe_guc_fwif.h, struct guc_um_queue_params
struct FaultQueue {
	uint64_t dma_address;
	uint32_t address;
	uint32_t size;
	uint32_t reserved[4];
};

// Linux: xe_guc_fwif.h, struct guc_um_init_params
struct FaultQueues {
	uint64_t response_timeout_us;
	uint32_t reserved[6];
	// Page faults, the responses to them, and access counters.
	std::array<FaultQueue, 3> queues;
};
static_assert(sizeof(FaultQueues) == 32 + 3 * 32);

// The start of the ADS. Linux: xe_guc_ads.c, struct __guc_ads_blob
struct Ads {
	AdsHeader header;
	Policies policies;
	SystemInfo system_info;
	PerEngine<EngineUsage> engine_usage;
	FaultQueues fault_queues;
};

#pragma mark - Workarounds in the firmware

// Keys of key-length-value entries: the key takes the upper 16 bits of the first dword and the
// length of the value in dwords the lower ones. Linux: abi/guc_klvs_abi.h, enum xe_guc_klv_ids
enum class Workaround : uint16_t {
	ClearRcsmAtLateRestore = 0x9008,
	BackToBackRenderResets = 0x9009,
	ResetBatchStackOnVfSwitch = 0x900B,
	ClearIndirectRingState = 0x900E,
};

#pragma mark - Messages

// The first dword of a message. Linux: abi/guc_messages_abi.h
namespace message {
inline constexpr uint32_t from_guc = 1u << 31;
inline constexpr unsigned type_shift = 28;
inline constexpr uint32_t type_mask = 0b111;
// Of a response.
inline constexpr uint32_t data_mask = 0xFFF'FFFF;
// Of a failure.
inline constexpr unsigned hint_shift = 16;
inline constexpr uint32_t hint_mask = 0xFFF;
inline constexpr uint32_t error_mask = 0xFFFF;
} // namespace message

enum class MessageType : uint8_t {
	Request = 0,
	Busy = 3,
	Retry = 5,
	Failure = 6,
	Success = 7,
};

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Action : uint16_t {
	Configure = 0x0508,
	GetHwconfig = 0x4100,
	// Enables or disables the buffers for messages.
	ControlMessageBuffers = 0x4509,
};

// The keys of Action::Configure, with values of 64 bits except for the sizes. Linux:
// abi/guc_klvs_abi.h, GUC_KLV_SELF_CFG_*
enum class ConfigKey : uint16_t {
	RequestRing = 0x0902,
	RequestDescriptor = 0x0903,
	RequestRingSize = 0x0904,
	ResponseRing = 0x0905,
	ResponseDescriptor = 0x0906,
	ResponseRingSize = 0x0907,
};

// What the last scratch register reports as long as the GuC cannot send messages. Linux:
// xe_guc_fwif.h, enum xe_guc_recv_message
namespace early_message {
inline constexpr uint32_t crash_dump = 1u << 1;
inline constexpr uint32_t exception = 1u << 30;
} // namespace early_message

} // namespace ptl::guc
