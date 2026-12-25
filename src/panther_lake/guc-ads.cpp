#include <lil/imports.h>
#include <span>
#include <utility>

#include "regs/guc.hpp"
#include "src/gpu.hpp"
#include "src/panther_lake/gt.hpp"
#include "src/panther_lake/guc-abi.hpp"
#include "src/panther_lake/guc.hpp"
#include "src/panther_lake/ptl.hpp"

using namespace ptl::guc;

namespace {

constexpr size_t page_size = 4096;

constexpr size_t page_align(size_t size) { return (size + page_size - 1) & ~(page_size - 1); }

// The registers of a context, at the start of its image, and the image of the render engine without
// the page of its status. Linux: xe_lrc.c, xe_lrc_reg_size() and xe_gt_lrc_hang_replay_size()
constexpr size_t context_registers_size = 96 * 4;
constexpr size_t render_context_size = 3 * page_size;
constexpr size_t context_status_size = page_size;

// What apply_settings() programs, and the registers that write_ads() adds.
constexpr size_t max_saved_registers = ptl::gt::max_engine_registers + 3;

// The parts of the ADS, all of which the header points to. Linux: xe_guc_ads.c
constexpr size_t saved_registers_offset = sizeof(Ads);
constexpr size_t default_image_offset =
    page_align(saved_registers_offset + max_saved_registers * sizeof(SavedRegister));
constexpr size_t workarounds_offset =
    default_image_offset + context_status_size + render_context_size;
constexpr size_t max_workarounds_dw = page_size / 4;
constexpr size_t capture_offset = workarounds_offset + page_size;
constexpr size_t private_data_offset = capture_offset + page_size;

// Linux: xe_guc_fwif.h, GLOBAL_POLICY_*
constexpr uint32_t dpc_promote_time_us = 500'000;
constexpr uint32_t max_work_items = 15;

// Both kinds of ADS start with this.
template <Generation G>
Ads *write_common(GpuImpl<G> *gpu, const LilGucBuffer &buffer) {
	memset(buffer.data, 0, buffer.size);
	auto ads = static_cast<Ads *>(buffer.data);

	ads->header.policies = buffer.address + offsetof(Ads, policies);
	ads->header.system_info = buffer.address + offsetof(Ads, system_info);
	ads->header.private_data = buffer.address + private_data_offset;

	// Linux: xe_guc_ads.c, guc_policies_init()
	ads->policies.dpc_promote_time_us = dpc_promote_time_us;
	ads->policies.max_work_items = max_work_items;
	ads->policies.is_valid = 1;

	// Linux: xe_guc_ads.c, guc_mapping_table_init_invalid() and guc_doorbell_init()
	for (auto &instances : ads->system_info.instances)
		instances.fill(max_engine_instances);
	auto doorbells = ptl::gt::read<regs::guc::DIST_DBS_POPULATED>(gpu);
	ads->system_info.doorbells_per_sqidi =
	    regs::get<regs::guc::DIST_DBS_POPULATED::DoorbellsPerSqidi>(doorbells) + 1u;
	return ads;
}

// Linux: xe_guc_ads.c, guc_mmio_regset_write_one()
SavedRegister saved_register(const ptl::gt::State &gt, const ptl::gt::EngineRegister &reg) {
	SavedRegister saved{.address = reg.address, .value = 0, .flags = 0, .mask = 0};
	if (reg.masked)
		saved.flags |= saved_register_flags::masked;
	if (auto steering = ptl::gt::steering_of(reg.address)) {
		auto target = gt.steering[std::to_underlying(*steering)];
		saved.flags |= saved_register_flags::needs_steering
		               | uint32_t{target.group} << saved_register_flags::group_shift
		               | uint32_t{target.instance} << saved_register_flags::instance_shift;
	}
	return saved;
}

// Returns the size in bytes. Linux: xe_guc_ads.c, guc_waklv_init()
size_t write_workarounds(std::span<uint32_t, max_workarounds_dw> out) {
	size_t count = 0;
	auto add = [&](Workaround key, auto... values) {
		out[count++] = uint32_t{std::to_underlying(key)} << 16 | sizeof...(values);
		((out[count++] = values), ...);
	};

	// Wa_13011645652; the value is that of register 0xB04 after RC6.
	add(Workaround::ClearRcsmAtLateRestore, uint32_t{0xC40});
	// Wa_14022293748 and Wa_22019794406
	add(Workaround::BackToBackRenderResets);
	// Wa_16026508708
	add(Workaround::ResetBatchStackOnVfSwitch);
	// Wa_14025515070
	add(Workaround::ClearIndirectRingState);
	return count * sizeof(uint32_t);
}

} // namespace

namespace ptl::guc {

size_t ads_size(const FirmwareInfo &firmware) {
	return private_data_offset + page_align(firmware.private_data_size);
}

size_t context_size() { return context_status_size + render_context_size; }

size_t default_context_offset() { return default_image_offset; }

template <Generation G>
    requires GenIn<G, regs::PTL>
void write_minimal_ads(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const LilGucBuffer &ads) {
	lil_assert(ads.size >= ads_size(firmware));
	write_common(gpu, ads);
}

template <Generation G>
    requires GenIn<G, regs::PTL>
void write_ads(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const LilGucBuffers &buffers) {
	const auto &buffer = buffers.ads;
	lil_assert(buffer.size >= ads_size(firmware));
	auto ads = write_common(gpu, buffer);
	auto &header = ads->header;
	auto bytes = static_cast<uint8_t *>(buffer.data);

	// lil leaves the other engines out, which are not used.
	ads->system_info.enabled_engines[render_class] = 1;
	ads->system_info.instances[render_class][0] = 0;

	// Linux: xe_guc_ads.c, guc_mmio_regset_write()
	auto saved = reinterpret_cast<SavedRegister *>(bytes + saved_registers_offset);
	uint16_t num_saved = 0;
	auto save = [&](const gt::EngineRegister &reg) {
		lil_assert(num_saved < max_saved_registers);
		saved[num_saved++] = saved_register(gpu->gt, reg);
	};
	std::array<gt::EngineRegister, gt::max_engine_registers> registers;
	auto num_registers = gt::engine_registers(gpu, regs::Engine::Render, registers);
	for (size_t i = 0; i < num_registers; i++)
		save(registers[i]);
	for (auto address :
	     {regs::gt::RING_HWS_PGA::addresses[0],
	      regs::gt::RING_IMR::addresses[0],
	      regs::gt::RING_IDLEDLY::addresses[0]})
		save({.address = address, .masked = false});
	header.saved_registers[render_class][0] = {
	    .address = static_cast<uint32_t>(buffer.address + saved_registers_offset),
	    .count = num_saved,
	    .reserved = 0,
	};

	// The image itself is only known once the engine has saved one. Linux: xe_guc_ads.c,
	// guc_golden_lrc_init()
	header.default_contexts[render_class] = buffer.address + default_image_offset;
	header.engine_state_sizes[render_class] = render_context_size - context_registers_size;

	// The GuC does not capture any registers: all lists are the same empty one. Linux:
	// xe_guc_ads.c, guc_capture_prep_lists()
	const uint32_t empty_list = buffer.address + capture_offset;
	for (size_t owner = 0; owner < num_capture_owners; owner++) {
		for (size_t i = 0; i < num_capture_classes; i++) {
			header.capture_class[owner][i] = empty_list;
			header.capture_instance[owner][i] = empty_list;
		}
		header.capture_global[owner] = empty_list;
	}

	header.workarounds_low = buffer.address + workarounds_offset;
	header.workarounds_size = write_workarounds(
	    std::span<uint32_t, max_workarounds_dw>{
	        reinterpret_cast<uint32_t *>(bytes + workarounds_offset), max_workarounds_dw
	    }
	);

	// Linux: xe_guc_ads.c, guc_um_init_params()
	header.fault_queues = buffer.address + offsetof(Ads, fault_queues);
	auto &queues = ads->fault_queues.queues;
	const uint32_t queue_size = buffers.fault_queues.size / queues.size();
	for (uint32_t i = 0; i < queues.size(); i++) {
		queues[i].dma_address = buffers.fault_queues_dma + i * queue_size;
		queues[i].address = buffers.fault_queues.address + i * queue_size;
		queues[i].size = queue_size;
	}
	ads->fault_queues.response_timeout_us = ~uint64_t{0};
}

template void
write_minimal_ads(GpuImpl<Generation::PantherLake> *, const FirmwareInfo &, const LilGucBuffer &);
template void
write_ads(GpuImpl<Generation::PantherLake> *, const FirmwareInfo &, const LilGucBuffers &);

} // namespace ptl::guc
