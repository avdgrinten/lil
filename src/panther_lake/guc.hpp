#pragma once

#include <lil/intel.h>
#include <optional>
#include <stddef.h>
#include <stdint.h>

#include "regs/gt.hpp"
#include "src/base.hpp"

// The GuC, the microcontroller that schedules the engines of the GT and controls its frequency. lil
// loads its firmware; the user of lil talks to it afterwards.

namespace ptl::guc {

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
void write_minimal_ads(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const LilGucBuffer &ads);

// Fills the ADS for a firmware that schedules the engines.
template <Generation G>
    requires GenIn<G, regs::PTL>
void write_ads(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const LilGucBuffers &buffers);

// Implements LilGpu::guc_buffer_sizes().
LilError buffer_sizes(const void *firmware, size_t size, LilGucBuffers *buffers);

// Implements LilGpu::guc_load().
template <Generation G>
    requires GenIn<G, regs::PTL>
LilError load(GpuImpl<G> *gpu, const LilGucBuffers &buffers, size_t *hwconfig_size);

// Implements LilGpu::guc_abandon().
template <Generation G>
    requires GenIn<G, regs::PTL>
void abandon(GpuImpl<G> *gpu);

// Implements LilGpu::gt_frequencies().
template <Generation G>
    requires GenIn<G, regs::PTL>
LilGtFrequencies frequencies(GpuImpl<G> *gpu);

} // namespace ptl::guc
