#include <lil/imports.h>
#include <span>
#include <utility>

#include "regs/guc.hpp"
#include "src/gpu.hpp"
#include "src/panther_lake/gt-caching.hpp"
#include "src/panther_lake/gt.hpp"
#include "src/panther_lake/guc-abi.hpp"
#include "src/panther_lake/guc.hpp"
#include "src/panther_lake/ptl.hpp"
#include "src/pci.hpp"

using namespace ptl::guc;
using namespace regs::guc;
using regs::Engine;
using regs::get;
using regs::GucDmaEnd;
using regs::GucMessage;
using regs::GucScratch;

namespace {

// Linux v7.3 asks for this version, but also runs older ones. Linux: xe_uc_fw.c,
// XE_GUC_FIRMWARE_DEFS
constexpr uint8_t required_major = 70;
constexpr uint8_t required_minor = 54;

// The sizes that Linux uses without CONFIG_DRM_XE_DEBUG. Linux: xe_guc_log.h
constexpr size_t kib = 1024;
constexpr size_t mib = 1024 * kib;
constexpr size_t log_state_size = 4 * kib;
constexpr size_t log_events_size = 64 * kib;
constexpr size_t log_crash_dump_size = 16 * kib;
constexpr size_t log_capture_size = 1 * mib;
constexpr size_t log_size =
    log_state_size + log_events_size + log_crash_dump_size + log_capture_size;

// Linux: xe_guc_ads.c, GUC_UM_QUEUE_SIZE and GUC_UM_HW_QUEUE_MAX
constexpr size_t fault_queues_size = 3 * 64 * kib;

// Linux allocates what the GuC asks for; the table takes about 1 KiB.
constexpr size_t max_hwconfig_size = 16 * kib;

// Linux: xe_guc_ct.c, CTB_H2G_BUFFER_SIZE and CTB_G2H_BUFFER_SIZE
constexpr size_t request_ring_size = 4 * kib;
constexpr size_t response_ring_size = 128 * kib;

// Linux: xe_hw_engine.c, hw_engine_init()
constexpr size_t engine_status_size = 4 * kib;

// The layout of the WOPCM. Linux: xe_wopcm.c
constexpr uint32_t wopcm_size = 8 * mib;
constexpr uint32_t wopcm_context_reserved = 36 * kib;
// Below the GuC's part, where the HuC's firmware would be.
constexpr uint32_t wopcm_reserved = 16 * kib;
// In the GuC's part, of which the second half is its stack.
constexpr uint32_t guc_wopcm_reserved = 16 * kib;
constexpr uint32_t guc_stack_reserved = 8 * kib;
// The offset of the firmware in the GuC's part.
constexpr uint32_t firmware_offset = 8 * kib;

// Linux: xe_guc.c, xe_guc_reset(), guc_prevent_fw_dma_failure_on_reset(), guc_wait_ucode() and
// xe_guc_mmio_send_recv(), and xe_uc_fw.c, uc_fw_xfer()
constexpr uint64_t reset_timeout_us = 5'000;
constexpr uint64_t idle_flow_timeout_us = 100'000;
constexpr uint64_t dma_timeout_us = 100'000;
constexpr uint64_t start_timeout_ms = 3'000;
constexpr uint64_t slow_start_ms = 200;
constexpr uint64_t response_timeout_us = 50'000;
constexpr uint64_t busy_timeout_us = 2'000'000;
constexpr unsigned max_message_tries = 8;

// Linux: xe_gt_mcr.c, HWCONFIG_ATTR_MAX_SLICES and HWCONFIG_ATTR_MAX_SUBSLICES
constexpr uint32_t hwconfig_max_slices = 1;
constexpr uint32_t hwconfig_max_dss = 70;

constexpr unsigned to_mhz(unsigned ratio) { return (ratio * 50 + 1) / 3; }

const char *describe(GUC_STATUS::Firmware state) {
	using enum GUC_STATUS::Firmware;
	switch (state) {
		case DeviceMismatch:
			return "the firmware is for another device";
		case PreproductionMismatch:
			return "the firmware is for a preproduction stepping, or the other way around";
		case InvalidGucType:
			return "the firmware is for another GuC";
		case HwconfigStart:
			return "the firmware is still reading out the hwconfig table";
		case HwconfigError:
			return "the firmware cannot read out the hwconfig table";
		case BootromMismatch:
			return "the firmware does not support this boot ROM";
		case DpcError:
			return "the firmware's scheduler failed";
		case Exception:
			return "exception in the firmware";
		case InvalidInitData:
			return "the firmware rejects the parameters or the ADS";
		case InvalidMpuData:
			return "the firmware rejects its memory protection data";
		case InvalidSaveRestoreList:
			return "the firmware rejects a register in the list of saved registers";
		case InvalidWorkaround:
			return "the firmware rejects the workarounds";
		case InvalidFeature:
			return "the firmware rejects the features";
		case Ready:
			return "the firmware is running";
	}
	return nullptr;
}

const char *describe(GUC_STATUS::Bootrom state) {
	using enum GUC_STATUS::Bootrom;
	switch (state) {
		case NoKeyFound:
			return "the boot ROM does not have the key of the firmware";
		case ProductionKeyCheckFailed:
			return "the boot ROM rejects the firmware's key for this part";
		case SignatureCheckFailed:
			return "the boot ROM rejects the firmware's signature";
		case PavpcFailed:
			return "the boot ROM rejects the PAVPC setup";
		case WopcmFailed:
			return "the boot ROM rejects the WOPCM setup";
		case LoadLocationFailed:
			return "the boot ROM rejects the location of the firmware";
		case JumpFailed:
			return "the boot ROM cannot start the firmware";
		case Rc6ContextFailed:
			return "the boot ROM rejects the RC6 setup";
		case IncorrectMpuMap:
			return "the boot ROM rejects the memory protection data";
		case Exception:
			return "exception in the boot ROM";
	}
	return nullptr;
}

// How the start of the firmware ended; without a value while it goes on. Linux: xe_guc.c,
// guc_load_done()
template <Generation G>
std::optional<bool> start_result(regs::Value<GUC_STATUS, G> status) {
	auto firmware = get<GUC_STATUS::FirmwareState>(status);
	if (firmware == GUC_STATUS::Firmware::Ready)
		return true;
	if ((firmware != GUC_STATUS::Firmware::HwconfigStart && describe(firmware))
	    || describe(get<GUC_STATUS::BootromState>(status)))
		return false;
	return std::nullopt;
}

template <Generation G>
unsigned actual_mhz(GpuImpl<G> *gpu) {
	return to_mhz(get<GT_FREQUENCY::Actual>(ptl::gt::read<GT_FREQUENCY>(gpu)));
}

template <Generation G>
unsigned requested_mhz(GpuImpl<G> *gpu) {
	return to_mhz(get<GT_FREQUENCY_REQUEST::Requested>(ptl::gt::read<GT_FREQUENCY_REQUEST>(gpu)));
}

// Asks for a frequency until the GuC controls it. Linux: xe_guc_pc.c, pc_set_cur_freq()
template <Generation G>
void request_frequency(GpuImpl<G> *gpu, uint16_t ratio) {
	using Mode = RP_CONTROL::SoftwareMode;
	auto mmio = gpu->mmio();
	regs::write<RP_CONTROL>(mmio, RP_CONTROL::SoftwareRequests{Mode::Enabled});
	regs::write<GT_FREQUENCY_REQUEST>(mmio, GT_FREQUENCY_REQUEST::Requested{ratio});
	lil_usleep(100);
	regs::write<RP_CONTROL>(mmio, RP_CONTROL::SoftwareRequests{Mode::Disabled});
}

// Logs everything about the GuC, while the GT is awake.
template <Generation G>
void log_registers(GpuImpl<G> *gpu) {
	auto status = ptl::gt::read<GUC_STATUS>(gpu);
	auto firmware = describe(get<GUC_STATUS::FirmwareState>(status));
	auto bootrom = describe(get<GUC_STATUS::BootromState>(status));
	lil_log(
	    ERROR,
	    "gt: GuC status %#x: firmware %#x, boot ROM %#x, core %u, authentication %u, in reset %u\n",
	    status.raw(),
	    static_cast<unsigned>(std::to_underlying(get<GUC_STATUS::FirmwareState>(status))),
	    static_cast<unsigned>(std::to_underlying(get<GUC_STATUS::BootromState>(status))),
	    static_cast<unsigned>(get<GUC_STATUS::Core>(status)),
	    static_cast<unsigned>(get<GUC_STATUS::Authentication>(status)),
	    get<GUC_STATUS::InReset>(status) ? 1u : 0u
	);
	if (firmware || bootrom)
		lil_log(ERROR, "gt: GuC: %s\n", firmware ? firmware : bootrom);

	lil_log(
	    ERROR,
	    "gt: GuC header info %#x, boot hash check %#x, SRAM status %#x, DMA control %#x, WOPCM "
	    "offset %#x, size %#x, %u MHz of %u MHz\n",
	    ptl::gt::read<GUC_HEADER_INFO>(gpu).raw(),
	    ptl::gt::read<GUC_BOOT_HASH_CHK>(gpu).raw(),
	    ptl::gt::read<GUC_SRAM_STATUS>(gpu).raw(),
	    ptl::gt::read<GUC_DMA_CTRL>(gpu).raw(),
	    ptl::gt::read<GUC_WOPCM_OFFSET>(gpu).raw(),
	    ptl::gt::read<GUC_WOPCM_SIZE>(gpu).raw(),
	    actual_mhz(gpu),
	    requested_mhz(gpu)
	);

	auto scratch = [&](uint8_t i) {
		return ptl::gt::read<GUC_SOFT_SCRATCH>(gpu, static_cast<GucScratch>(i)).raw();
	};
	for (uint8_t i = 0; i < 16; i += 4)
		lil_log(
		    ERROR,
		    "gt: GuC scratch %2u: %08x %08x %08x %08x\n",
		    i,
		    scratch(i),
		    scratch(i + 1),
		    scratch(i + 2),
		    scratch(i + 3)
		);
}

// Logs what the engine is doing, while the GT is awake.
template <Generation G>
void log_engine(GpuImpl<G> *gpu, Engine engine) {
	using namespace regs::gt;
	auto name = regs::IndexValues<Engine>::values[std::to_underlying(engine)].name;
	lil_log(
	    ERROR,
	    "gt: %s engine: context %#x, ring %#x (control %#x) from %#x to %#x, status page %#x\n",
	    name,
	    ptl::gt::read<RING_CURRENT_LRCA>(gpu, engine).raw(),
	    ptl::gt::read<RING_START>(gpu, engine).raw(),
	    ptl::gt::read<RING_CTL>(gpu, engine).raw(),
	    ptl::gt::read<RING_HEAD>(gpu, engine).raw(),
	    ptl::gt::read<RING_TAIL>(gpu, engine).raw(),
	    ptl::gt::read<RING_HWS_PGA>(gpu, engine).raw()
	);
	lil_log(
	    ERROR,
	    "gt: %s engine: command %#x at %#x%08x, units done %#x, errors %#x and %#x, masked "
	    "interrupts %#x\n",
	    name,
	    ptl::gt::read<RING_IPEHR>(gpu, engine).raw(),
	    ptl::gt::read<RING_ACTHD_HIGH>(gpu, engine).raw(),
	    ptl::gt::read<RING_ACTHD>(gpu, engine).raw(),
	    ptl::gt::read<RING_INSTDONE>(gpu, engine).raw(),
	    ptl::gt::read<RING_EIR>(gpu, engine).raw(),
	    ptl::gt::read<RING_ESR>(gpu, engine).raw(),
	    ptl::gt::read<RING_IMR>(gpu, engine).raw()
	);
}

// Linux: xe_guc_pc.c, xe_guc_pc_fini_hw()
template <Generation G>
void give_up(GpuImpl<G> *gpu) {
	log_registers(gpu);
	request_frequency(gpu, get<RP_STATE_CAP::Lowest>(ptl::gt::read<RP_STATE_CAP>(gpu)));
}

// Gives the GuC its part of the WOPCM, unless the BIOS did. Linux: xe_wopcm.c,
// xe_wopcm_init()
template <Generation G>
bool init_wopcm(GpuImpl<G> *gpu, const FirmwareInfo &firmware) {
	auto mmio = gpu->mmio();
	auto read_layout = [&] {
		struct {
			uint32_t base, size;
			bool locked;
		} layout;
		auto base = ptl::gt::read<GUC_WOPCM_OFFSET>(gpu);
		auto size = ptl::gt::read<GUC_WOPCM_SIZE>(gpu);
		layout.base = get<GUC_WOPCM_OFFSET::Offset>(base);
		layout.size = get<GUC_WOPCM_SIZE::Size>(size);
		layout.locked = get<GUC_WOPCM_OFFSET::Valid>(base) && get<GUC_WOPCM_SIZE::Locked>(size);
		return layout;
	};

	auto layout = read_layout();
	const bool was_locked = layout.locked;
	if (!was_locked) {
		constexpr uint32_t size =
		    (wopcm_size - wopcm_context_reserved - wopcm_reserved) & ~uint32_t{0xFFF};
		regs::write<GUC_WOPCM_SIZE>(mmio, GUC_WOPCM_SIZE::Size{size});
		regs::write<GUC_WOPCM_OFFSET>(mmio, GUC_WOPCM_OFFSET::Offset{wopcm_reserved});
		layout = read_layout();
	}
	lil_log(
	    INFO,
	    "gt: the GuC has %u KiB of WOPCM at %u KiB, set by %s\n",
	    static_cast<unsigned>(layout.size / kib),
	    static_cast<unsigned>(layout.base / kib),
	    was_locked ? "the BIOS" : "lil"
	);

	constexpr uint32_t usable = wopcm_size - wopcm_context_reserved;
	if (!layout.locked || layout.base < wopcm_reserved || layout.base >= usable
	    || layout.size > usable - layout.base
	    || layout.size < firmware.upload_size() + guc_wopcm_reserved + guc_stack_reserved) {
		lil_log(ERROR, "gt: the GuC's firmware does not fit into the WOPCM\n");
		return false;
	}
	return true;
}

// Linux: xe_guc.c, xe_guc_reset()
template <Generation G>
bool reset(GpuImpl<G> *gpu) {
	auto mmio = gpu->mmio();

	// Wa_14025883347. Linux: xe_guc.c, guc_prevent_fw_dma_failure_on_reset()
	if (!get<GUC_STATUS::InReset>(ptl::gt::read<GUC_STATUS>(gpu))
	    && get<GUC_BOOT_HASH_CHK::FirmwareValid>(ptl::gt::read<GUC_BOOT_HASH_CHK>(gpu))) {
		auto idle = ptl::gt::read<GUC_MAX_IDLE_COUNT>(gpu);
		ptl::gt::write(gpu, idle.set(GUC_MAX_IDLE_COUNT::DisableIdleFlow{true}));
		if (!ptl::wait_for(idle_flow_timeout_us, [&] {
			    return get<GUC_STATUS::FirmwareState>(ptl::gt::read<GUC_STATUS>(gpu))
			           == GUC_STATUS::Firmware::Ready;
		    }))
			lil_log(WARNING, "gt: the GuC is not ready before its reset\n");
		if (!ptl::wait_for(reset_timeout_us, [&] {
			    return !get<GUC_SRAM_STATUS::Handling>(ptl::gt::read<GUC_SRAM_STATUS>(gpu));
		    }))
			lil_log(WARNING, "gt: the GuC does not finish with its SRAM before its reset\n");
	}

	regs::write<GDRST>(mmio, GDRST::Guc{true});
	if (!ptl::wait_for(reset_timeout_us, [&] {
		    return !get<GDRST::Guc>(ptl::gt::read<GDRST>(gpu));
	    })) {
		lil_log(ERROR, "gt: the reset of the GuC does not finish\n");
		return false;
	}
	if (!get<GUC_STATUS::InReset>(ptl::gt::read<GUC_STATUS>(gpu))) {
		lil_log(ERROR, "gt: the GuC is not in reset after its reset\n");
		return false;
	}

	// Linux does not do this, and appears to lose them.
	ptl::gt::apply_guc_settings(gpu);
	return true;
}

// Linux: xe_guc.c, guc_init_params() and guc_init_params_post_hwconfig()
template <Generation G>
Parameters parameters(GpuImpl<G> *gpu, const LilGucBuffers &buffers, uint32_t features) {
	constexpr size_t page = 4 * kib;
	constexpr uint32_t log = log_flags::valid | log_flags::notify_on_half_full
	                         | log_flags::capture_in_mib
	                         | (log_crash_dump_size / page - 1) << log_flags::crash_dump_shift
	                         | (log_events_size / page - 1) << log_flags::events_shift
	                         | (log_capture_size / mib - 1) << log_flags::capture_shift;
	return {
	    // The addresses are those of pages; bit 12 is the lowest one here and bit 1 there.
	    .log = log | buffers.log.address,
	    .features = features,
	    .debug = debug_flags::log_disabled,
	    .ads = buffers.ads.address >> 12 << 1,
	    .device_id = uint32_t{gpu->template pci_read<uint16_t>(PCI_HDR_DEVICE_ID)} << 16
	                 | gpu->template pci_read<uint8_t>(PCI_HDR_REVISION_ID),
	};
}

// Copies the firmware to the GuC, which is in reset, and starts it. Linux: xe_guc.c,
// __xe_guc_upload()
template <Generation G>
bool
start(GpuImpl<G> *gpu, const FirmwareInfo &firmware, GpuAddr address, const Parameters &params) {
	auto mmio = gpu->mmio();

	// The firmware starts faster at a high frequency.
	request_frequency(gpu, get<RP_STATE_CAP::Highest>(ptl::gt::read<RP_STATE_CAP>(gpu)));

	// Linux: xe_guc.c, guc_write_params()
	uint32_t values[sizeof(Parameters) / sizeof(uint32_t)];
	memcpy(values, &params, sizeof(params));
	auto write_scratch = [&](size_t i, uint32_t value) {
		regs::write<GUC_SOFT_SCRATCH>(
		    mmio, static_cast<GucScratch>(i), regs::Value<GUC_SOFT_SCRATCH, G>{value}
		);
	};
	write_scratch(0, 0);
	for (size_t i = 0; i < std::size(values); i++)
		write_scratch(1 + i, values[i]);

	// Linux: xe_guc.c, guc_prepare_xfer()
	regs::write<GUC_SHIM_CONTROL>(
	    mmio,
	    GUC_SHIM_CONTROL::Mocs{ptl::gt::mocs_uncached},
	    GUC_SHIM_CONTROL::ClockGating{true},
	    GUC_SHIM_CONTROL::ReadCacheForWopcm{true},
	    GUC_SHIM_CONTROL::ReadCacheForSram{true},
	    GUC_SHIM_CONTROL::ReadCache{true}
	);
	regs::write<GT_PM_CONFIG>(mmio, GT_PM_CONFIG::Doorbells{true});
	auto masked_interrupts = ptl::gt::read<PMINTRMSK>(gpu);
	ptl::gt::write(gpu, masked_interrupts.set(PMINTRMSK::AratExpired{false}));

	// Linux: xe_guc.c, guc_xfer_rsa()
	regs::write<GUC_RSA_ADDRESS>(
	    mmio, GUC_RSA_ADDRESS::Address{static_cast<uint32_t>(address + firmware.upload_size())}
	);

	// Linux: xe_uc_fw.c, uc_fw_xfer()
	auto set_end = [&](GucDmaEnd end, uint32_t end_address, GUC_DMA_ADDRESS_HIGH::Space space) {
		regs::write<GUC_DMA_ADDRESS_LOW>(mmio, end, GUC_DMA_ADDRESS_LOW::Address{end_address});
		regs::write<GUC_DMA_ADDRESS_HIGH>(mmio, end, GUC_DMA_ADDRESS_HIGH::AddressSpace{space});
	};
	set_end(GucDmaEnd::Source, address, GUC_DMA_ADDRESS_HIGH::Space::Gtt);
	set_end(GucDmaEnd::Destination, firmware_offset, GUC_DMA_ADDRESS_HIGH::Space::Wopcm);
	regs::write<GUC_DMA_SIZE>(
	    mmio, GUC_DMA_SIZE::Bytes{static_cast<uint32_t>(firmware.upload_size())}
	);
	regs::write_masked<GUC_DMA_CTRL>(mmio, GUC_DMA_CTRL::Firmware{true}, GUC_DMA_CTRL::Start{true});
	bool copied = ptl::wait_for(dma_timeout_us, [&] {
		return !get<GUC_DMA_CTRL::Start>(ptl::gt::read<GUC_DMA_CTRL>(gpu));
	});
	if (!copied)
		lil_log(ERROR, "gt: the GuC's firmware is not copied in time\n");
	regs::write_masked<GUC_DMA_CTRL>(mmio, GUC_DMA_CTRL::Firmware{false});
	if (!copied)
		return false;

	// Linux: xe_guc.c, guc_wait_ucode()
	std::optional<bool> result;
	uint64_t waited_ms = 0;
	while (!(result = start_result(ptl::gt::read<GUC_STATUS>(gpu)))
	       && waited_ms < start_timeout_ms) {
		lil_sleep(1);
		waited_ms++;
	}
	if (!result.value_or(false)) {
		lil_log(
		    ERROR,
		    "gt: the GuC's firmware %s after %u ms\n",
		    result ? "failed" : "has not started",
		    static_cast<unsigned>(waited_ms)
		);
		return false;
	}
	lil_log(
	    waited_ms > slow_start_ms ? WARNING : INFO,
	    "gt: the GuC is running after %u ms, status %#x, at %u MHz of %u MHz\n",
	    static_cast<unsigned>(waited_ms),
	    ptl::gt::read<GUC_STATUS>(gpu).raw(),
	    actual_mhz(gpu),
	    requested_mhz(gpu)
	);
	return true;
}

// Sends a request through registers, which works without any setup, and returns the data of the
// response. Linux: xe_guc.c, xe_guc_mmio_send_recv()
template <Generation G>
std::optional<uint32_t> send(GpuImpl<G> *gpu, Action action, std::span<const uint32_t, 3> data) {
	auto mmio = gpu->mmio();
	const unsigned id = std::to_underlying(action);
	auto write = [&](size_t i, uint32_t value) {
		regs::write<GUC_MESSAGE>(
		    mmio, static_cast<GucMessage>(i), regs::Value<GUC_MESSAGE, G>{value}
		);
	};

	uint32_t reply = 0;
	auto type = [&] {
		return static_cast<MessageType>(reply >> message::type_shift & message::type_mask);
	};
	for (unsigned tries = 1; tries <= max_message_tries; tries++) {
		static_assert(std::to_underlying(MessageType::Request) == 0);
		write(0, id);
		for (size_t i = 0; i < data.size(); i++)
			write(1 + i, data[i]);
		// The message has to arrive before the interrupt.
		(void)ptl::gt::read<GUC_MESSAGE>(gpu, static_cast<GucMessage>(data.size()));
		regs::write<GUC_HOST_INTERRUPT>(mmio, regs::Value<GUC_HOST_INTERRUPT, G>{});

		auto poll = [&](uint64_t timeout_us, auto done) {
			return ptl::wait_for(timeout_us, [&] {
				reply = ptl::gt::read<GUC_MESSAGE>(gpu, GucMessage{0}).raw();
				return (reply & message::from_guc) && done();
			});
		};
		bool answered = poll(response_timeout_us, [] { return true; });
		if (answered && type() == MessageType::Busy)
			answered = poll(busy_timeout_us, [&] { return type() != MessageType::Busy; });
		if (!answered) {
			lil_log(ERROR, "gt: the GuC does not answer request %#x (%#x)\n", id, reply);
			return std::nullopt;
		}

		if (type() == MessageType::Success)
			return reply & message::data_mask;
		if (type() != MessageType::Retry)
			break;
		lil_sleep(tries);
	}

	if (type() == MessageType::Failure)
		lil_log(
		    ERROR,
		    "gt: the GuC rejects request %#x with error %#x, hint %#x\n",
		    id,
		    reply & message::error_mask,
		    reply >> message::hint_shift & message::hint_mask
		);
	else
		lil_log(ERROR, "gt: the GuC answers request %#x with %#x\n", id, reply);
	return std::nullopt;
}

// Calls visit(attribute, values) for each entry of the hwconfig table; false if it is malformed.
// Linux: xe_guc_hwconfig.c, xe_guc_hwconfig_dump()
template <typename F>
bool for_each_attribute(std::span<const uint32_t> table, F visit) {
	while (!table.empty()) {
		if (table.size() < 2 || table[1] > table.size() - 2)
			return false;
		visit(table[0], table.subspan(2, table[1]));
		table = table.subspan(2 + table[1]);
	}
	return true;
}

// Reads the hwconfig table and returns its size in bytes. Linux: xe_guc_hwconfig.c,
// xe_guc_hwconfig_init()
template <Generation G>
std::optional<size_t> read_hwconfig(GpuImpl<G> *gpu, const LilGucBuffer &buffer) {
	auto request = [&](GpuAddr address, uint32_t size) {
		const uint32_t data[] = {address, 0, size};
		return send(gpu, Action::GetHwconfig, data);
	};
	auto size = request(0, 0);
	if (!size)
		return std::nullopt;
	if (!*size || *size % sizeof(uint32_t) || *size > buffer.size) {
		lil_log(ERROR, "gt: a hwconfig table of %u bytes is not supported\n", *size);
		return std::nullopt;
	}
	if (!request(buffer.address, *size))
		return std::nullopt;

	std::span table{static_cast<const uint32_t *>(buffer.data), *size / sizeof(uint32_t)};
	unsigned num_attributes = 0;
	uint32_t max_slices = 0;
	uint32_t max_dss = 0;
	bool valid =
	    for_each_attribute(table, [&](uint32_t attribute, std::span<const uint32_t> values) {
		    num_attributes++;
		    if (values.size() != 1)
			    return;
		    if (attribute == hwconfig_max_slices)
			    max_slices = values[0];
		    if (attribute == hwconfig_max_dss)
			    max_dss = values[0];
	    });

	// The whole table, as it depends on the GPU what userspace gets to see.
	for (size_t i = 0; i < table.size(); i += 8) {
		auto at = [&](size_t j) { return i + j < table.size() ? table[i + j] : 0; };
		lil_log(
		    INFO,
		    "gt: hwconfig %03zu: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		    i,
		    at(0),
		    at(1),
		    at(2),
		    at(3),
		    at(4),
		    at(5),
		    at(6),
		    at(7)
		);
	}
	if (!valid) {
		lil_log(ERROR, "gt: the hwconfig table is malformed\n");
		return std::nullopt;
	}
	lil_log(
	    INFO,
	    "gt: the hwconfig table has %u attributes in %zu dwords; at most %u slices and %u DSS\n",
	    num_attributes,
	    table.size(),
	    max_slices,
	    max_dss
	);
	// Linux: xe_gt_mcr.c, dss_per_group()
	if (max_slices && max_dss && (max_dss + max_slices - 1) / max_slices != ptl::gt::dss_per_group)
		lil_log(WARNING, "gt: lil expects %u DSS per group for steering\n", ptl::gt::dss_per_group);
	return *size;
}

// Linux: xe_guc.c, guc_self_cfg()
template <Generation G>
bool configure(GpuImpl<G> *gpu, ConfigKey key, uint16_t num_dwords, uint32_t value) {
	const uint32_t data[] = {uint32_t{std::to_underlying(key)} << 16 | num_dwords, value, 0};
	auto known = send(gpu, Action::Configure, data);
	if (known && *known != 1)
		lil_log(ERROR, "gt: the GuC does not know key %#x\n", std::to_underlying(key));
	return known && *known == 1;
}

// Lets the GuC exchange messages through the buffers. Linux: xe_guc_ct.c, __xe_guc_ct_start()
template <Generation G>
bool enable_messages(GpuImpl<G> *gpu, const LilGucBuffers &buffers) {
	struct Keys {
		ConfigKey descriptor, ring, size;
	};
	auto set_up = [&](const LilGucBuffer &buffer, const Keys &keys) {
		memset(buffer.data, 0, buffer.size);
		return configure(gpu, keys.descriptor, 2, buffer.address)
		       && configure(gpu, keys.ring, 2, buffer.address + LIL_GUC_RING_OFFSET)
		       && configure(gpu, keys.size, 1, buffer.size - LIL_GUC_RING_OFFSET);
	};
	using enum ConfigKey;
	if (!set_up(buffers.requests, {RequestDescriptor, RequestRing, RequestRingSize})
	    || !set_up(buffers.responses, {ResponseDescriptor, ResponseRing, ResponseRingSize}))
		return false;
	const uint32_t enable[] = {1, 0, 0};
	if (!send(gpu, Action::ControlMessageBuffers, enable))
		return false;

	// Linux: xe_guc.c, guc_handle_mmio_msg()
	constexpr GucScratch early{15};
	auto messages = ptl::gt::read<GUC_SOFT_SCRATCH>(gpu, early).raw();
	regs::write<GUC_SOFT_SCRATCH>(gpu->mmio(), early, regs::Value<GUC_SOFT_SCRATCH, G>{});
	if (messages & (early_message::crash_dump | early_message::exception)) {
		lil_log(ERROR, "gt: the GuC reports a failure during its start (%#x)\n", messages);
		return false;
	}
	return true;
}

template <Generation G>
std::optional<size_t>
load_twice(GpuImpl<G> *gpu, const FirmwareInfo &firmware, const LilGucBuffers &buffers) {
	auto mmio = gpu->mmio();

	// The GTT has just got the buffers. Linux: xe_guc_tlb_inval.c, send_tlb_inval_ggtt()
	regs::write<GUC_TLB_INV_DESC1>(mmio, GUC_TLB_INV_DESC1::Invalidate{true});
	regs::write<GUC_TLB_INV_DESC0>(mmio, GUC_TLB_INV_DESC0::Valid{true});

	// Linux: xe_hw_engine.c, xe_hw_engine_enable_ring()
	for (auto engine : regs::all<Engine, G>) {
		const auto &status = buffers.engine_status[std::to_underlying(engine)];
		regs::write<regs::gt::RING_HWS_PGA>(
		    mmio, engine, regs::Value<regs::gt::RING_HWS_PGA, G>{status.address}
		);
	}

	// The first load only serves to read the hwconfig table. Linux: xe_guc.c,
	// xe_guc_min_load_for_hwconfig()
	if (!init_wopcm(gpu, firmware) || !reset(gpu))
		return std::nullopt;
	write_minimal_ads(gpu, firmware, buffers.ads);
	if (!start(gpu, firmware, buffers.firmware.address, parameters(gpu, buffers, 0)))
		return std::nullopt;
	auto hwconfig_size = read_hwconfig(gpu, buffers.hwconfig);
	if (!hwconfig_size)
		return std::nullopt;

	// Linux: xe_guc.c, xe_guc_upload()
	if (!reset(gpu))
		return std::nullopt;
	write_ads(gpu, firmware, buffers);
	constexpr uint32_t features = feature_flags::slpc | feature_flags::lite_restore;
	if (!start(gpu, firmware, buffers.firmware.address, parameters(gpu, buffers, features))
	    || !enable_messages(gpu, buffers))
		return std::nullopt;
	return hwconfig_size;
}

FirmwareInfo::Version to_version(uint32_t raw) {
	return {
	    .major = static_cast<uint8_t>(raw >> 16),
	    .minor = static_cast<uint8_t>(raw >> 8),
	    .patch = static_cast<uint8_t>(raw),
	};
}

} // namespace

namespace ptl::guc {

size_t FirmwareInfo::upload_size() const { return sizeof(FirmwareHeader) + code_size; }

// Linux: xe_uc_fw.c, parse_css_header() and guc_read_css_info()
std::optional<FirmwareInfo> parse_firmware(const void *data, size_t size) {
	FirmwareHeader header;
	if (size < sizeof(header)) {
		lil_log(ERROR, "gt: the GuC's firmware file has no header\n");
		return std::nullopt;
	}
	memcpy(&header, data, sizeof(header));

	const uint64_t dw = sizeof(uint32_t);
	const uint64_t signature_dw =
	    uint64_t{header.signature_size_dw} + header.modulus_size_dw + header.exponent_size_dw;
	const uint64_t signature_size = header.signature_size_dw * dw;
	// The GuC only reads signatures of more than 256 bytes from memory.
	if (header.header_size_dw * dw != sizeof(header) + signature_dw * dw
	    || header.size_dw < header.header_size_dw || signature_size <= 256
	    || size < sizeof(header) + (header.size_dw - header.header_size_dw) * dw + signature_size) {
		lil_log(ERROR, "gt: the header of the GuC's firmware is malformed\n");
		return std::nullopt;
	}

	FirmwareInfo info{
	    .code_size = (header.size_dw - header.header_size_dw) * dw,
	    .signature_size = signature_size,
	    .private_data_size = header.private_data_size,
	    .version = to_version(header.release_version),
	    .submission_version = to_version(header.submission_version),
	};
	const auto &version = info.version;
	lil_log(
	    INFO,
	    "gt: GuC firmware %u.%u.%u, %zu bytes of code, %zu KiB of private data\n",
	    version.major,
	    version.minor,
	    version.patch,
	    info.code_size,
	    info.private_data_size / kib
	);
	if (version.major != required_major || version.minor < required_minor) {
		lil_log(
		    ERROR, "gt: lil needs a GuC firmware %u.%u or later\n", required_major, required_minor
		);
		return std::nullopt;
	}
	return info;
}

LilError buffer_sizes(const void *firmware, size_t size, LilGucBuffers *buffers) {
	auto info = parse_firmware(firmware, size);
	if (!info)
		return LIL_UNSUPPORTED;
	buffers->firmware.size = size;
	buffers->ads.size = ads_size(*info);
	buffers->log.size = log_size;
	buffers->hwconfig.size = max_hwconfig_size;
	buffers->requests.size = LIL_GUC_RING_OFFSET + request_ring_size;
	buffers->responses.size = LIL_GUC_RING_OFFSET + response_ring_size;
	buffers->fault_queues.size = fault_queues_size;
	for (size_t i = 0; i < LIL_NUM_ENGINES; i++) {
		auto engine = static_cast<Engine>(i);
		buffers->engine_status[i].size = engine_status_size;
		buffers->context_size[i] = context_size(engine);
		buffers->default_context_offset[i] = default_context_offset(engine);
	}
	buffers->submission_major = info->submission_version.major;
	buffers->submission_minor = info->submission_version.minor;
	buffers->submission_patch = info->submission_version.patch;
	return LIL_SUCCESS;
}

template <Generation G>
    requires GenIn<G, regs::PTL>
LilError load(GpuImpl<G> *gpu, const LilGucBuffers &buffers, size_t *hwconfig_size) {
	auto firmware = parse_firmware(buffers.firmware.data, buffers.firmware.size);
	if (!firmware)
		return LIL_UNSUPPORTED;
	for (auto buffer :
	     {&buffers.ads,
	      &buffers.log,
	      &buffers.hwconfig,
	      &buffers.requests,
	      &buffers.responses,
	      &buffers.engine_status[LIL_ENGINE_RENDER],
	      &buffers.engine_status[LIL_ENGINE_COPY0],
	      &buffers.engine_status[LIL_ENGINE_COPY8],
	      &buffers.fault_queues}) {
		if (!buffer->data) {
			lil_log(ERROR, "gt: a buffer of the GuC is missing\n");
			return LIL_NO_RESOURCES;
		}
	}

	gt::ForceWake<G> wake{gpu};
	if (!wake.awake())
		return LIL_TIMEOUT;

	auto size = load_twice(gpu, *firmware, buffers);
	if (!size) {
		give_up(gpu);
		return LIL_TIMEOUT;
	}
	*hwconfig_size = *size;

	// This also shows if the resets of the GuC lose any other setting.
	gt::verify_settings(gpu);
	return LIL_SUCCESS;
}

template <Generation G>
    requires GenIn<G, regs::PTL>
void abandon(GpuImpl<G> *gpu) {
	gt::ForceWake<G> wake{gpu};
	for (auto engine : regs::all<Engine, G>)
		log_engine(gpu, engine);
	give_up(gpu);
}

template <Generation G>
    requires GenIn<G, regs::PTL>
LilGtFrequencies frequencies(GpuImpl<G> *gpu) {
	gt::ForceWake<G> wake{gpu};
	auto range = gt::read<RP_STATE_CAP>(gpu);
	return {
	    .actual = actual_mhz(gpu),
	    .requested = requested_mhz(gpu),
	    .lowest = to_mhz(get<RP_STATE_CAP::Lowest>(range)),
	    .highest = to_mhz(get<RP_STATE_CAP::Highest>(range)),
	};
}

template void abandon(GpuImpl<Generation::PantherLake> *);
template LilGtFrequencies frequencies(GpuImpl<Generation::PantherLake> *);
template LilError load(GpuImpl<Generation::PantherLake> *, const LilGucBuffers &, size_t *);

} // namespace ptl::guc
