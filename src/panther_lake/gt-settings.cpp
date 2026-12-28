#include <algorithm>
#include <lil/imports.h>

#include "src/gpu.hpp"
#include "src/panther_lake/gt-caching.hpp"
#include "src/panther_lake/gt.hpp"
#include "src/panther_lake/ptl.hpp"

using namespace regs::gt;
using regs::Engine;
using regs::get;
using regs::MocsIndex;
using regs::NonPrivSlot;
using regs::PatIndex;

// The registers of the GT that lil sets once, as opposed to those that work with contexts. A reset
// of the GT loses them.

namespace {

// Bits of a register that lil sets.
struct Setting {
	// What the setting is for, to report it.
	const char *name;
	uint32_t address;
	// Whether the register is a masked one, see regs::write_masked().
	bool masked;
	uint32_t mask;
	uint32_t value;
	// The bits of mask that can be read back.
	uint32_t readable = mask;
};

template <regs::SingleRegister Reg, Generation G, typename... Fs>
constexpr Setting setting(const char *name, Fs... fields) {
	return {
	    .name = name,
	    .address = Reg::addresses[0],
	    .masked = Reg::masked,
	    .mask = regs::detail::mask_of<Reg, G>(fields...),
	    .value = regs::Value<Reg, G>{}.set(fields...).raw(),
	};
}

template <typename Reg, Generation G, typename... Fs>
constexpr Setting engine_setting(Engine engine, const char *name, Fs... fields) {
	return {
	    .name = name,
	    .address = Reg::addresses[std::to_underlying(engine)],
	    .masked = Reg::masked,
	    .mask = regs::detail::mask_of<Reg, G>(fields...),
	    .value = regs::Value<Reg, G>{}.set(fields...).raw(),
	};
}

// Sets all bits of the register.
template <typename Reg, Generation G>
constexpr Setting full_setting(const char *name, size_t slot, regs::Value<Reg, G> value) {
	static_assert(!Reg::masked);
	return {
	    .name = name,
	    .address = Reg::addresses[slot],
	    .masked = false,
	    .mask = ~uint32_t{0},
	    .value = value.raw(),
	};
}

template <typename Reg, Generation G>
constexpr regs::Value<Reg, G> pat_value(const ptl::gt::PatEntry &entry) {
	return regs::Value<Reg, G>{}.set(
	    PAT_INDEX::NoPromote{entry.no_promote},
	    PAT_INDEX::Compressed{entry.compressed},
	    PAT_INDEX::L3Class{entry.l3_class},
	    PAT_INDEX::L3Policy{static_cast<PAT_INDEX::L3>(entry.l3_policy)},
	    PAT_INDEX::L4Policy{static_cast<PAT_INDEX::L4>(entry.l4_policy)},
	    PAT_INDEX::CoherencyMode{static_cast<PAT_INDEX::Coherency>(entry.coherency)}
	);
}

// The entries of lil.h's vmem_map().
static_assert(pat_value<PAT_INDEX, Generation::PantherLake>(ptl::gt::pat_table[2]).raw() == 0x0F);
static_assert(pat_value<PAT_INDEX, Generation::PantherLake>(ptl::gt::pat_table[3]).raw() == 0x3C);

// Whether there are groups without a DSS before one with a DSS. Linux: xe_gt_topology.c,
// xe_gt_has_discontiguous_dss_groups()
bool has_discontiguous_dss_groups(const ptl::gt::Topology &topology) {
	bool gap = false;
	for (unsigned dss = 0; dss < 32 * topology.geometry_dss.size(); dss += ptl::gt::dss_per_group) {
		bool present = false;
		for (unsigned i = 0; i < ptl::gt::dss_per_group; i++)
			present |= topology.has_dss(dss + i);
		if (present && gap)
			return true;
		gap |= !present;
	}
	return false;
}

// The settings that a reset of the GuC loses. Linux: xe_wa.c, gt_was
template <Generation G, typename F>
void for_each_guc_setting(F visit) {
	visit(
	    setting<GUC_INTR_CHICKEN, G>(
	        "Wa_16028005424", GUC_INTR_CHICKEN::DisableSignalingEngines{true}
	    )
	);
}

// Linux: xe_tuning.c, gt_tunings, and xe_wa.c, gt_was
template <Generation G, typename F>
void for_each_gt_tuning(const ptl::gt::State &gt, F visit) {
	visit(setting<L3SQCREG5, G>("L3 cache", L3SQCREG5::PwmTimerInitialValue{0x7F}));
	if (gt.compression) {
		visit(
		    setting<CCCHKNREG1, G>(
		        "compression overfetch",
		        CCCHKNREG1::CompressionPerfFix{false},
		        CCCHKNREG1::L3CompressionControl{true}
		    )
		);
		visit(
		    setting<L3SQCREG2, G>(
		        "compressed read overfetch", L3SQCREG2::CompressedReadOverfetch{true}
		    )
		);
	}
	visit(
	    setting<L3SQCREG3, G>(
	        "compressed partial write overfetch", L3SQCREG3::CompressedPartialWriteOverfetch{true}
	    )
	);
	visit(
	    setting<STATELESS_COMPRESSION_CTRL, G>(
	        "stateless compression", STATELESS_COMPRESSION_CTRL::UnifiedFormat{0}
	    )
	);
}

// Lets batches read and write the register Reg.
template <typename Reg, Generation G>
constexpr Setting nonpriv_setting(const char *name, uint8_t slot) {
	return full_setting(
	    name,
	    slot,
	    regs::Value<RCS_FORCE_TO_NONPRIV, G>{}.set(
	        RCS_FORCE_TO_NONPRIV::AccessMode{RCS_FORCE_TO_NONPRIV::Mode::ReadWrite},
	        RCS_FORCE_TO_NONPRIV::Address{Reg::addresses[0]}
	    )
	);
}

// The settings that every engine has, which a reset of the engine loses as well. Linux: xe_wa.c,
// engine_was, and xe_hw_engine.c, engine_sr
template <Generation G, typename F>
void for_each_ring_setting(const ptl::gt::State &gt, Engine engine, F visit) {
	if (gt.graphics.number() <= 3001)
		visit(
		    engine_setting<RING_PSMI_CTL, G>(
		        engine, "Wa_16023105232", RING_PSMI_CTL::DisableSemaphoreIdleMessage{true}
		    )
		);

	constexpr uint8_t uncached = ptl::gt::mocs_uncached;
	visit(
	    engine_setting<RING_CMD_CCTL, G>(
	        engine,
	        "default MOCS",
	        RING_CMD_CCTL::WriteMocs{uncached},
	        RING_CMD_CCTL::ReadMocs{uncached}
	    )
	);
	visit(engine_setting<RING_HWSTAM, G>(engine, "status page", RING_HWSTAM::Masked{~uint32_t{0}}));
	visit(
	    engine_setting<RING_GFX_MODE, G>(
	        engine, "engine mode", RING_GFX_MODE::DisableLegacyMode{true}
	    )
	);
	visit(
	    engine_setting<RING_CSFE_CHICKEN1, G>(
	        engine, "priority memory reads", RING_CSFE_CHICKEN1::PriorityMemoryRead{true}
	    )
	);
}

// The settings that only the render engine has, which a reset of the engine loses as well. The
// workarounds of registers that belong to a context are not among them. Linux: xe_tuning.c,
// engine_tunings, xe_wa.c, engine_was, xe_hw_engine.c, engine_sr, and xe_reg_whitelist.c,
// register_whitelist
template <Generation G, typename F>
void for_each_render_setting(const ptl::gt::State &gt, F visit) {
	auto version = gt.graphics.number();

	visit(setting<RT_CTRL, G>("any-hit shaders", RT_CTRL::DisableNullQuery{true}));
	visit(
	    setting<HALF_SLICE_CHICKEN7, G>(
	        "Wa_14021402888", HALF_SLICE_CHICKEN7::DisableClearOptimization{true}
	    )
	);
	visit(
	    setting<TDL_TSL_CHICKEN, G>(
	        "Wa_13012615864", TDL_TSL_CHICKEN::DisableResourceCheckSpr{true}
	    )
	);
	if (version <= 3000 && has_discontiguous_dss_groups(gt.topology))
		visit(setting<TDL_CHICKEN, G>("Wa_18041344222", TDL_CHICKEN::DisableEuStallSampling{true}));
	visit(
	    setting<TDL_CHICKEN, G>("Wa_14023061436", TDL_CHICKEN::DisableQidWaitForThreadNotRun{true})
	);
	visit(setting<RCU_MODE, G>("compute engines", RCU_MODE::ComputeEngines{true}));

	visit(nonpriv_setting<FF_MODE, G>("Wa_14024997852", 0));
	visit(nonpriv_setting<VFLSKPD, G>("Wa_14024997852", 1));
}

// Linux has no other settings for the copy engines of this graphics IP.
template <Generation G, typename F>
void for_each_engine_setting(const ptl::gt::State &gt, Engine engine, F visit) {
	for_each_ring_setting<G>(gt, engine, visit);
	if (engine == Engine::Render)
		for_each_render_setting<G>(gt, visit);
}

// The settings of the registers that each context of the render engine has values of its own for.
// Linux: xe_wa.c, lrc_was, xe_tuning.c, lrc_tunings, and xe_hw_engine.c, lrc_setup
template <Generation G, typename F>
void for_each_context_setting(const ptl::gt::State &gt, F visit) {
	visit(setting<CHICKEN_RASTER_2, G>("Wa_14021567978", CHICKEN_RASTER_2::TbimrFastClip{true}));
	visit(setting<FF_MODE, G>("Wa_14026781792", FF_MODE::DisableTePatchControl{true}));
	visit(
	    setting<COMMON_SLICE_CHICKEN4, G>(
	        "Wa_22021007897 and hardware filtering",
	        COMMON_SLICE_CHICKEN4::SbePushConstantBehindFix{true},
	        COMMON_SLICE_CHICKEN4::HardwareFiltering{true}
	    )
	);
	visit(
	    setting<SLICE_COMMON_ECO_CHICKEN1, G>(
	        "Wa_14024681466", SLICE_COMMON_ECO_CHICKEN1::FastClearValignFix{true}
	    )
	);
	if (!gt.mid_thread_preemption)
		visit(
		    setting<RCS_CS_CHICKEN1, G>(
		        "preemption",
		        RCS_CS_CHICKEN1::ComputePreemption{RCS_CS_CHICKEN1::Level::ThreadGroup}
		    )
		);
}

// Keeps the engine's idle delay below the time after which it may power down. Linux:
// xe_hw_engine.c, adjust_idledly(), Wa_16023105232
template <Generation G>
void limit_idle_delay(GpuImpl<G> *gpu, Engine engine) {
	constexpr uint64_t wait_time_unit_ns = 640;
	const uint64_t khz = gpu->gt.timestamp_khz;
	if (!khz)
		return;

	auto delay = ptl::gt::read<RING_IDLEDLY>(gpu, engine);
	uint64_t wait_ns =
	    wait_time_unit_ns
	    * get<RING_PWRCTX_MAXCNT::IdleWaitTime>(ptl::gt::read<RING_PWRCTX_MAXCNT>(gpu, engine));
	uint64_t delay_ns = get<RING_IDLEDLY::IdleDelay>(delay) * uint64_t{8'000'000} / khz;
	if (delay_ns < wait_ns && !get<RING_IDLEDLY::InhibitSwitchUntilPreempted>(delay))
		return;

	constexpr uint64_t max_delay =
	    regs::detail::mask_of<RING_IDLEDLY, G>(RING_IDLEDLY::IdleDelay{});
	uint64_t limit = wait_ns ? std::min((wait_ns - 1) * khz / 8'000'000, max_delay) : 0;
	auto limited =
	    regs::Value<RING_IDLEDLY, G>{}.set(RING_IDLEDLY::IdleDelay{static_cast<uint32_t>(limit)});
	lil_log(
	    INFO,
	    "gt: limiting the idle delay of the %s engine from %#x to %#x\n",
	    regs::IndexValues<Engine>::values[std::to_underlying(engine)].name,
	    delay.raw(),
	    limited.raw()
	);
	ptl::gt::write(gpu, engine, limited);
}

// Calls visit() for each setting, in the order in which they are applied.
template <Generation G, typename F>
void for_each_setting(const ptl::gt::State &gt, F visit) {
	// Linux: xe_pat.c, program_pat_mcr(). It only sets how the page tables are accessed on discrete
	// GPUs.
	for (auto i : regs::all<PatIndex, G>) {
		auto slot = std::to_underlying(i);
		visit(full_setting("PAT", slot, pat_value<PAT_INDEX, G>(ptl::gt::pat_table[slot])));
	}
	auto ats = full_setting("PAT", 0, pat_value<PAT_ATS, G>(ptl::gt::pat_ats));
	// On graphics IP 30.01, the caching policies read as 0.
	ats.readable = regs::detail::mask_of<PAT_ATS, G>(PAT_INDEX::CoherencyMode{});
	visit(ats);

	// The GT does not sleep until the GuC manages RC6. Linux: xe_gt_idle.c, xe_gt_idle_disable_c6()
	visit(full_setting("RC6", 0, regs::Value<RC_CONTROL, G>{}));
	auto rc_state = full_setting("RC6", 0, regs::Value<RC_STATE, G>{});
	// Linux does not say what it reads as.
	rc_state.readable = 0;
	visit(rc_state);

	// Linux: xe_gt.c, xe_gt_enable_comp_1wcoh()
	if (gt.compression) {
		constexpr const char *name = "coherent compression";
		visit(setting<GAMREQSTRM_CTRL, G>(name, GAMREQSTRM_CTRL::CompressedOneWay{true}));
		visit(setting<GAMWALK_CTRL, G>(name, GAMWALK_CTRL::CompressedOneWay{true}));
	}

	for_each_gt_tuning<G>(gt, visit);
	for_each_guc_setting<G>(visit);

	// Linux: xe_mocs.c, __init_mocs_table()
	for (auto i : regs::all<MocsIndex, G>) {
		auto slot = std::to_underlying(i);
		const auto &table = ptl::gt::mocs_table;
		const auto &entry = table[slot < table.size() ? slot : ptl::gt::mocs_unused_entry];
		visit(full_setting(
		    "MOCS",
		    slot,
		    regs::Value<GLOB_MOCS, G>{}.set(
		        GLOB_MOCS::IgnorePat{entry.ignore_pat},
		        GLOB_MOCS::L3Policy{static_cast<PAT_INDEX::L3>(entry.l3_policy)},
		        GLOB_MOCS::L4Policy{static_cast<PAT_INDEX::L4>(entry.l4_policy)}
		    )
		));
	}

	for (auto engine : regs::all<Engine, G>)
		for_each_engine_setting<G>(gt, engine, visit);
}

// Linux: xe_reg_sr.c, apply_one_mmio()
template <Generation G>
void apply(GpuImpl<G> *gpu, const Setting &s) {
	uint32_t rest = 0;
	if (s.masked)
		rest = s.mask << 16;
	else if (s.mask != ~uint32_t{0})
		rest = ptl::gt::read_raw(gpu, s.address) & ~s.mask;
	ptl::gt::write_raw(gpu, s.address, rest | s.value);
}

} // namespace

namespace ptl::gt {

template <Generation G>
    requires GenIn<G, regs::PTL>
void apply_settings(GpuImpl<G> *gpu) {
	for_each_setting<G>(gpu->gt, [&](const Setting &s) { apply(gpu, s); });

	// Scanout depends on the PAT, so that is only used if it holds what lil wrote.
	gpu->gt.pat_programmed = true;
	for (uint8_t i = 0; i <= 3; i++) {
		if (read<PAT_INDEX>(gpu, static_cast<PatIndex>(i)).raw()
		    != pat_value<PAT_INDEX, G>(pat_table[i]).raw())
			gpu->gt.pat_programmed = false;
	}
	for (auto engine : regs::all<Engine, G>)
		limit_idle_delay(gpu, engine);
}

template <Generation G>
    requires GenIn<G, regs::PTL>
void apply_guc_settings(GpuImpl<G> *gpu) {
	for_each_guc_setting<G>([&](const Setting &s) { apply(gpu, s); });
}

template <Generation G>
    requires GenIn<G, regs::PTL>
bool verify_settings(GpuImpl<G> *gpu) {
	// Linux: xe_reg_sr.c, xe_reg_sr_readback_check()
	unsigned count = 0;
	unsigned different = 0;
	for_each_setting<G>(gpu->gt, [&](const Setting &s) {
		count++;
		auto actual = read_raw(gpu, s.address) & s.readable;
		auto expected = s.value & s.readable;
		if (actual == expected)
			return;
		different++;
		lil_log(
		    WARNING,
		    "gt: verify: %s: register %#x & %#x is %#x instead of %#x\n",
		    s.name,
		    s.address,
		    s.readable,
		    actual,
		    expected
		);
	});
	lil_log(INFO, "gt: %u of %u settings read back as programmed\n", count - different, count);
	return !different;
}

template <Generation G>
    requires GenIn<G, regs::PTL>
size_t engine_registers(
    const GpuImpl<G> *gpu,
    regs::Engine engine,
    std::array<EngineRegister, max_engine_registers> &registers
) {
	size_t count = 0;
	for_each_engine_setting<G>(gpu->gt, engine, [&](const Setting &s) {
		for (size_t i = 0; i < count; i++) {
			if (registers[i].address == s.address)
				return;
		}
		lil_assert(count < registers.size());
		registers[count++] = {.address = s.address, .masked = s.masked};
	});
	return count;
}

template <Generation G>
    requires GenIn<G, regs::PTL>
size_t context_registers(
    const GpuImpl<G> *gpu, std::array<ContextRegister, max_context_registers> &registers
) {
	size_t count = 0;
	for_each_context_setting<G>(gpu->gt, [&](const Setting &s) {
		lil_assert(count < registers.size());
		auto steering = steering_of(s.address);
		auto target = steering ? gpu->gt.steering[std::to_underlying(*steering)] : SteeringTarget{};
		registers[count++] = {
		    .address = s.address,
		    .mask = s.mask,
		    .value = s.value,
		    .masked = s.masked,
		    .replicated = steering.has_value(),
		    .group = target.group,
		    .instance = target.instance,
		};
	});
	return count;
}

template size_t context_registers(
    const GpuImpl<Generation::PantherLake> *, std::array<ContextRegister, max_context_registers> &
);
template size_t engine_registers(
    const GpuImpl<Generation::PantherLake> *,
    regs::Engine,
    std::array<EngineRegister, max_engine_registers> &
);
template void apply_settings(GpuImpl<Generation::PantherLake> *);
template void apply_guc_settings(GpuImpl<Generation::PantherLake> *);
template bool verify_settings(GpuImpl<Generation::PantherLake> *);

} // namespace ptl::gt
