#pragma once

#include <array>
#include <lil/intel.h>
#include <optional>
#include <span>
#include <stddef.h>
#include <stdint.h>

#include "regs/gt.hpp"
#include "src/base.hpp"

// The GuC, the microcontroller that schedules the engines of the GT and controls its frequency.

namespace ptl::guc {

// Memory that the GuC accesses, zeroed and mapped at address in the GTT.
struct Buffer {
	uint8_t *data = nullptr;
	GpuAddr address = 0;
	size_t size = 0;

	std::span<uint8_t> bytes() const { return {data, size}; }
};

// Where the ring of each buffer for messages starts. A descriptor precedes it. Linux:
// abi/guc_communication_ctb_abi.h, struct guc_ct_buffer_desc
inline constexpr size_t ring_offset = 4096;

// The buffers that the GuC needs. They are in use from load() on, also if that fails.
struct Buffers {
	// Mapped with PAT index 2: the contents of the firmware file ...
	Buffer firmware;
	// ... the data structures that lil passes to the firmware ...
	Buffer ads;
	// ... what the firmware logs ...
	Buffer log;
	// ... the hwconfig table, a description of the GPU that its drivers in userspace need ...
	Buffer hwconfig;
	// ... and the messages to and from the GuC, which it handles once load() returns.
	Buffer requests;
	Buffer responses;
	// The status page of each engine, mapped with PAT index 2 as well.
	std::array<Buffer, LIL_NUM_ENGINES> engine_status;
	// The queues of page faults. They are mapped with PAT index 3, not cached by the CPU, and
	// contiguous for the GPU's DMA, starting at fault_queues_dma.
	Buffer fault_queues;
	uint64_t fault_queues_dma = 0;
};

// What the header of the firmware file says.
struct FirmwareInfo {
	size_t code_size = 0;
	size_t signature_size = 0;
	// Memory in the ADS that only the firmware uses.
	size_t private_data_size = 0;

	struct Version {
		uint8_t major = 0;
		uint8_t minor = 0;
		uint8_t patch = 0;
	};

	Version version;
	// That of the interface for submitting jobs.
	Version submission_version;

	// What the GuC's DMA engine copies: the header and the code.
	size_t upload_size() const;
};

// Without a value if lil cannot use the firmware.
std::optional<FirmwareInfo> parse_firmware(const void *data, size_t size);

// The size of the additional data structures (ADS), through which the GuC gets everything that does
// not fit into its parameters.
size_t ads_size(const FirmwareInfo &firmware);

// The size of the image of a context of the engine, and the offset of the default one in the ADS.
size_t context_size(regs::Engine engine);
size_t default_context_offset(regs::Engine engine);

// Fills the ADS for a firmware that schedules nothing, which suffices to read the hwconfig table.
template <Generation G>
    requires GenIn<G, regs::PTL>
void write_minimal_ads(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const Buffer &ads);

// Fills the ADS for a firmware that schedules the engines.
template <Generation G>
    requires GenIn<G, regs::PTL>
void write_ads(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const Buffers &buffers);

// Sets the size of each buffer.
void set_buffer_sizes(const FirmwareInfo &firmware, size_t file_size, Buffers &buffers);

// Loads and starts the GuC, and returns the size of the hwconfig table in hwconfig_size. This may
// take seconds if it fails, and leaves the GT at its highest frequency.
template <Generation G>
    requires GenIn<G, regs::PTL>
LilError
load(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const Buffers &buffers, size_t *hwconfig_size);

// The functions below are called while the GT is awake.

// Logs what the engines and the GuC are doing, for a GT that does not work.
template <Generation G>
    requires GenIn<G, regs::PTL>
void log_state(GpuImpl<G> *gpu);

// Lowers the frequency of the GT, which the GuC does not control anymore. The second function has
// to follow after frequency_request_us.
template <Generation G>
    requires GenIn<G, regs::PTL>
void begin_lowest_frequency_request(GpuImpl<G> *gpu);
template <Generation G>
    requires GenIn<G, regs::PTL>
void end_frequency_request(GpuImpl<G> *gpu);

inline constexpr uint64_t frequency_request_us = 100;

// The frequencies of the GT in MHz.
struct Frequencies {
	unsigned actual;
	unsigned requested;
	unsigned lowest;
	unsigned highest;
};

template <Generation G>
    requires GenIn<G, regs::PTL>
Frequencies frequencies(GpuImpl<G> *gpu);

} // namespace ptl::guc
