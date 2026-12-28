#include <bit>
#include <lil/imports.h>

#include "src/gpu.hpp"
#include "src/panther_lake/gt.hpp"
#include "src/panther_lake/ptl.hpp"

using namespace regs::gt;
using regs::DssFuse;
using regs::Engine;
using regs::ForceWakeDomain;
using regs::get;
using regs::GtType;
using regs::PatIndex;

namespace {

// Linux waits for 10 us only (xe_gt_mcr.c, mcr_lock()).
constexpr uint64_t semaphore_timeout_us = 100;

// The first stepping without Wa_15015404425. Linux: xe_wa_oob.rules, 15015404425_disable
constexpr uint8_t revision_b0 = 4;

// Linux: xe_gt_mcr.c, init_steering_l3bank()
constexpr unsigned banks_per_node = 4;
// What MCR_SELECTOR::Group can hold; without any L3 node, the computed one is larger.
constexpr unsigned max_group = 31;

template <typename Index>
const char *name(Index index) {
	return regs::IndexValues<Index>::values[std::to_underlying(index)].name;
}

// Calls access() while lil owns MCR_SELECTOR.
template <Generation G, typename F>
auto with_steering(GpuImpl<G> *gpu, F access) {
	auto mmio = gpu->mmio();
	if (!regs::wait(mmio, STEER_SEMAPHORE::Acquired{true}, semaphore_timeout_us)
	    && !std::exchange(gpu->gt.semaphore_stuck, true))
		lil_log(WARNING, "gt: the firmware does not release the steering semaphore\n");
	struct Release {
		regs::Mmio<G> mmio;
		~Release() { regs::write<STEER_SEMAPHORE>(mmio, STEER_SEMAPHORE::Acquired{true}); }
	} release{mmio};
	return access(mmio);
}

template <Generation G>
ptl::gt::IpVersion read_version(regs::Mmio<G> mmio, GtType type) {
	auto id = regs::read<GMD_ID>(mmio, type);
	return {
	    .architecture = get<GMD_ID::Architecture>(id),
	    .release = get<GMD_ID::Release>(id),
	    .revision = get<GMD_ID::Revision>(id),
	};
}

// Linux: xe_gt_topology.c, xe_gt_topology_init()
template <Generation G>
ptl::gt::Topology read_topology(GpuImpl<G> *gpu) {
	ptl::gt::Topology topology{
	    .eus = get<EU_ENABLE::Eus>(ptl::gt::read<EU_ENABLE>(gpu)),
	    .l3_nodes = get<MIRROR_FUSE3::Nodes>(ptl::gt::read<MIRROR_FUSE3>(gpu)),
	    .l3_banks = get<MIRROR_L3BANK_ENABLE::Banks>(ptl::gt::read<MIRROR_L3BANK_ENABLE>(gpu)),
	};
	for (auto fuse : regs::all<DssFuse, G>) {
		auto i = std::to_underlying(fuse);
		topology.geometry_dss[i] =
		    get<GEOMETRY_DSS_ENABLE::Dss>(ptl::gt::read<GEOMETRY_DSS_ENABLE>(gpu, fuse));
		topology.compute_dss[i] =
		    get<COMPUTE_DSS_ENABLE::Dss>(ptl::gt::read<COMPUTE_DSS_ENABLE>(gpu, fuse));
	}
	return topology;
}

void log_topology(const ptl::gt::Topology &topology) {
	const auto &g = topology.geometry_dss;
	const auto &c = topology.compute_dss;
	lil_log(
	    INFO,
	    "gt: geometry DSS %08x %08x %08x, compute DSS %08x %08x %08x, EUs per DSS %08x, L3 nodes "
	    "%04x, L3 banks per node %08x\n",
	    g[0],
	    g[1],
	    g[2],
	    c[0],
	    c[1],
	    c[2],
	    topology.eus,
	    topology.l3_nodes,
	    topology.l3_banks
	);
}

// Selects instances that exist. Linux: xe_gt_mcr.c, init_steering_dss(), init_steering_l3bank() and
// init_steering_sqidi_psmi()
bool init_steering(ptl::gt::State &gt) {
	const auto &topology = gt.topology;

	unsigned num_dss = 32 * topology.geometry_dss.size();
	unsigned dss = 0;
	while (dss < num_dss && !topology.has_dss(dss))
		dss++;

	unsigned first_node = std::countr_zero(topology.l3_nodes);
	unsigned bank = 32 * first_node + std::countr_zero(topology.l3_banks);
	unsigned node = bank / banks_per_node;
	if (dss == num_dss || !topology.l3_banks || node > max_group)
		return false;

	auto set = [&](ptl::gt::Steering steering, unsigned group, unsigned instance) {
		gt.steering[std::to_underlying(steering)] = {
		    static_cast<uint8_t>(group), static_cast<uint8_t>(instance)
		};
	};
	set(ptl::gt::Steering::Dss, dss / ptl::gt::dss_per_group, dss % ptl::gt::dss_per_group);
	set(ptl::gt::Steering::L3Bank, node, bank % banks_per_node);
	set(ptl::gt::Steering::Node, node / 2, node % 2);
	set(ptl::gt::Steering::SqidiPsmi, first_node / 2, first_node % 2);
	return true;
}

// Linux: xe_gt_clock.c, xe_gt_clock_init()
template <Generation G>
uint32_t read_timestamp_khz(GpuImpl<G> *gpu) {
	auto config = ptl::gt::read<RPM_CONFIG0>(gpu);
	uint32_t crystal_khz = 0;
	switch (get<RPM_CONFIG0::CrystalClock>(config)) {
		case RPM_CONFIG0::Crystal::Mhz24:
			crystal_khz = 24'000;
			break;
		case RPM_CONFIG0::Crystal::Mhz19_2:
			crystal_khz = 19'200;
			break;
		case RPM_CONFIG0::Crystal::Mhz38_4:
			crystal_khz = 38'400;
			break;
		case RPM_CONFIG0::Crystal::Mhz25:
			crystal_khz = 25'000;
			break;
	}
	if (!crystal_khz)
		lil_log(WARNING, "gt: unknown crystal clock (%#x)\n", config.raw());
	return crystal_khz >> (3 - get<RPM_CONFIG0::CtcShift>(config));
}

// Reads a counter that has two registers. Linux: xe_query.c, hwe_read_timestamp()
template <typename Low, typename High, Generation G>
uint64_t read_counter(GpuImpl<G> *gpu, Engine engine) {
	auto high = ptl::gt::read<High>(gpu, engine).raw();
	while (true) {
		auto low = ptl::gt::read<Low>(gpu, engine).raw();
		// The lower register may have overflowed in between.
		auto high_after = ptl::gt::read<High>(gpu, engine).raw();
		if (high == high_after)
			return uint64_t{high} << 32 | low;
		high = high_after;
	}
}

} // namespace

namespace ptl::gt {

template <Generation G>
    requires GenIn<G, regs::PTL>
uint32_t read_raw(GpuImpl<G> *gpu, uint32_t address) {
	auto read = [&](regs::Mmio<G> mmio) {
		if (gpu->gt.flush_writes) {
			for (int i = 0; i < 4; i++)
				regs::write<WRITE_FLUSH>(mmio, regs::Value<WRITE_FLUSH, G>{});
		}
		return regs::read_raw(mmio, address);
	};

	auto steering = steering_of(address);
	if (!steering)
		return read(gpu->mmio());

	// Linux: xe_gt_mcr.c, rw_with_mcr_steering()
	auto target = gpu->gt.steering[std::to_underlying(*steering)];
	return with_steering(gpu, [&](regs::Mmio<G> mmio) {
		regs::write<MCR_SELECTOR>(
		    mmio,
		    MCR_SELECTOR::Multicast{true},
		    MCR_SELECTOR::Group{target.group},
		    MCR_SELECTOR::Instance{target.instance}
		);
		return read(mmio);
	});
}

template <Generation G>
    requires GenIn<G, regs::PTL>
void write_raw(GpuImpl<G> *gpu, uint32_t address, uint32_t value) {
	if (!steering_of(address)) {
		regs::write_raw(gpu->mmio(), address, value);
		return;
	}

	// MCR_SELECTOR::Multicast is always set outside of with_steering(). Linux: xe_gt_mcr.c,
	// xe_gt_mcr_multicast_write()
	with_steering(gpu, [&](regs::Mmio<G> mmio) { regs::write_raw(mmio, address, value); });
}

// Linux: xe_force_wake.c, xe_force_wake_get() and xe_force_wake_put()
template <Generation G>
    requires GenIn<G, regs::PTL>
void request_wake(GpuImpl<G> *gpu, ForceWakeDomain domain, bool awake) {
	regs::write_masked<FORCEWAKE>(gpu->mmio(), domain, FORCEWAKE::Kernel{awake});
}

template <Generation G>
    requires GenIn<G, regs::PTL>
bool is_wake_acknowledged(GpuImpl<G> *gpu, ForceWakeDomain domain, bool awake, uint32_t &ack) {
	auto value = read<FORCEWAKE_ACK>(gpu, domain);
	ack = value.raw();
	// All ones mean that the registers cannot be accessed at all.
	return get<FORCEWAKE_ACK::Kernel>(value) == awake && (!awake || ack != ~uint32_t{0});
}

void log_missing_acknowledgement(ForceWakeDomain domain, bool awake, uint32_t ack) {
	if (awake)
		lil_log(ERROR, "gt: the %s domain does not wake up (%#x)\n", name(domain), ack);
	else
		lil_log(WARNING, "gt: the %s domain does not acknowledge its release\n", name(domain));
}

template <Generation G>
    requires GenIn<G, regs::PTL>
ForceWake<G>::ForceWake(GpuImpl<G> *gpu) : gpu_{gpu} {
	for (auto domain : regs::all<ForceWakeDomain, G>)
		request_wake(gpu, domain, true);
	for (auto domain : regs::all<ForceWakeDomain, G>) {
		uint32_t ack = 0;
		if (wait_for(wake_timeout_us, [&] { return is_wake_acknowledged(gpu, domain, true, ack); }))
			continue;
		log_missing_acknowledgement(domain, true, ack);
		awake_ = false;
	}
}

template <Generation G>
    requires GenIn<G, regs::PTL>
ForceWake<G>::~ForceWake() {
	for (auto domain : regs::all<ForceWakeDomain, G>)
		request_wake(gpu_, domain, false);
	for (auto domain : regs::all<ForceWakeDomain, G>) {
		uint32_t ack = 0;
		if (!wait_for(wake_timeout_us, [&] {
			    return is_wake_acknowledged(gpu_, domain, false, ack);
		    }))
			log_missing_acknowledgement(domain, false, ack);
	}
}

template <Generation G>
    requires GenIn<G, regs::PTL>
bool init(GpuImpl<G> *gpu) {
	auto &gt = gpu->gt;
	gt.graphics = read_version(gpu->mmio(), GtType::Main);
	gt.media = read_version(gpu->mmio(), GtType::Media);
	gt.flush_writes = gt.media.revision < revision_b0;
	lil_log(
	    INFO,
	    "gt: graphics IP %u.%02u revision %u, media IP %u.%02u revision %u\n",
	    gt.graphics.architecture,
	    gt.graphics.release,
	    gt.graphics.revision,
	    gt.media.architecture,
	    gt.media.release,
	    gt.media.revision
	);
	// Linux: xe_pci.c, graphics_ips[], which has no 30.02
	auto version = gt.graphics.number();
	if (version < 3000 || version > 3005 || version == 3002) {
		lil_log(ERROR, "gt: this graphics IP is not supported\n");
		return false;
	}
	// The other versions have no workarounds for early steppings. Linux: xe_wa.c
	if (version == 3000 && gt.graphics.revision < revision_b0) {
		lil_log(ERROR, "gt: pre-production steppings are not supported\n");
		return false;
	}

	ForceWake<G> wake{gpu};
	if (!wake.awake())
		return false;

	gt.topology = read_topology(gpu);
	log_topology(gt.topology);
	if (!init_steering(gt)) {
		lil_log(ERROR, "gt: the fuses leave no DSS or no L3 bank\n");
		return false;
	}

	gt.timestamp_khz = read_timestamp_khz(gpu);
	// Linux: xe_device.c, probe_has_flat_ccs()
	gt.compression = get<FLAT_CCS_BASE_RANGE_LOWER::Enable>(read<FLAT_CCS_BASE_RANGE_LOWER>(gpu));
	// Linux: xe_hw_engine.c, xe_rtp_cfeg_wmtp_disabled()
	gt.mid_thread_preemption = !get<FUSE4::MidThreadPreemptionDisabled>(read<FUSE4>(gpu));
	lil_log(
	    INFO,
	    "gt: timestamps at %u kHz, compression %s, preemption %s\n",
	    gt.timestamp_khz,
	    gt.compression ? "available" : "disabled by the firmware",
	    gt.mid_thread_preemption ? "within threads" : "between thread groups"
	);

	auto pat = [&](uint8_t i) { return read<PAT_INDEX>(gpu, static_cast<PatIndex>(i)).raw(); };
	lil_log(
	    INFO, "gt: PAT entries before setup: %#x, %#x, %#x, %#x\n", pat(0), pat(1), pat(2), pat(3)
	);

	// Differences are only reported, as most settings do not keep the GT from working.
	apply_settings(gpu);
	verify_settings(gpu);
	return true;
}

// Linux: xe_query.c, query_gt_list(), and xe_gt_topology.c, load_l3_bank_mask()
template <Generation G>
    requires GenIn<G, regs::PTL>
LilGtInfo info(const GpuImpl<G> *gpu) {
	const auto &gt = gpu->gt;
	const auto &topology = gt.topology;
	LilGtInfo info{
	    .ip_major = gt.graphics.architecture,
	    .ip_minor = gt.graphics.release,
	    .ip_revision = gt.graphics.revision,
	    .timestamp_frequency = gt.timestamp_khz * 1000,
	    .compression = gt.compression,
	    .geometry_dss{},
	    .compute_dss{},
	    .eus_per_dss = topology.eus,
	    .l3_banks = 0,
	};
	static_assert(LIL_NUM_DSS_MASKS == std::tuple_size_v<decltype(topology.geometry_dss)>);
	for (size_t i = 0; i < LIL_NUM_DSS_MASKS; i++) {
		info.geometry_dss[i] = topology.geometry_dss[i];
		info.compute_dss[i] = topology.compute_dss[i];
	}
	for (unsigned node = 0; node < 2; node++) {
		if (topology.l3_nodes >> node & 1)
			info.l3_banks |= uint64_t{topology.l3_banks} << (32 * node);
	}
	return info;
}

template <Generation G>
    requires GenIn<G, regs::PTL>
void read_engine_clocks(GpuImpl<G> *gpu, regs::Engine engine, LilEngineClocks &clocks) {
	clocks.cpu_time = lil_get_time_ns();
	clocks.timestamp = read_counter<RING_TIMESTAMP, RING_TIMESTAMP_HIGH>(gpu, engine);
	clocks.cpu_duration = lil_get_time_ns() - clocks.cpu_time;
	clocks.context_runtime = read_counter<RING_CTX_TIMESTAMP, RING_CTX_TIMESTAMP_HIGH>(gpu, engine);
}

template uint32_t read_raw(GpuImpl<Generation::PantherLake> *, uint32_t);
template void write_raw(GpuImpl<Generation::PantherLake> *, uint32_t, uint32_t);
template void request_wake(GpuImpl<Generation::PantherLake> *, ForceWakeDomain, bool);
template bool
is_wake_acknowledged(GpuImpl<Generation::PantherLake> *, ForceWakeDomain, bool, uint32_t &);
template class ForceWake<Generation::PantherLake>;
template bool init(GpuImpl<Generation::PantherLake> *);
template LilGtInfo info(const GpuImpl<Generation::PantherLake> *);
template void
read_engine_clocks(GpuImpl<Generation::PantherLake> *, regs::Engine, LilEngineClocks &);

} // namespace ptl::gt
