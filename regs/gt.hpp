#pragma once

// GT and system agent registers.
//
// PTL: Linux v7.3, drivers/gpu/drm/xe/ (cited per register)

#include <array>
#include <stdint.h>

#include "regs/base.hpp"

namespace regs {

// The GTs of the GPU: the main one has the render, compute and copy engines, the media one the
// video engines. The registers of the media GT follow those of the main one at a distance of
// 0x380000.
//
// PTL: regs/xe_gt_regs.h, MEDIA_GT_GSI_OFFSET
enum class GtType : uint8_t { Main, Media };

template <>
struct IndexValues<GtType> {
	static constexpr IndexValue values[] = {{"main", PTL}, {"media", PTL}};
};

// The parts of the main GT that are woken up separately.
//
// PTL: xe_force_wake.c, xe_force_wake_init_gt() and xe_force_wake_init_engines()
enum class ForceWakeDomain : uint8_t { Gt, Render };

template <>
struct IndexValues<ForceWakeDomain> {
	static constexpr IndexValue values[] = {{"GT", PTL}, {"render", PTL}};
};

// The fuse registers of the dual subslices (DSS, Xe cores), each of which has 32 of them.
//
// PTL: xe_gt_topology.c, xe_gt_topology_init()
enum class DssFuse : uint8_t { Dss0, Dss32, Dss64 };

template <>
struct IndexValues<DssFuse> {
	static constexpr IndexValue values[] = {{"DSS 0", PTL}, {"DSS 32", PTL}, {"DSS 64", PTL}};
};

// The engines of the main GT that lil sets up.
//
// PTL: xe_hw_engine.c, engine_infos[]
enum class Engine : uint8_t { Render, Copy0, Copy8 };

template <>
struct IndexValues<Engine> {
	static constexpr IndexValue values[] = {{"render", PTL}, {"BCS0", PTL}, {"BCS8", PTL}};
};

// The registers of the render engine that let userspace access registers.
enum class NonPrivSlot : uint8_t {};

template <>
struct IndexValues<NonPrivSlot> {
	static constexpr std::array<IndexValue, 12> values{};
};

// The entries of the page attribute table (PAT), which page table entries select.
enum class PatIndex : uint8_t {};

template <>
struct IndexValues<PatIndex> {
	static constexpr std::array<IndexValue, 32> values{};
};

// The entries of the table of memory object control states (MOCS), which commands and surfaces
// select.
enum class MocsIndex : uint8_t {};

template <>
struct IndexValues<MocsIndex> {
	static constexpr std::array<IndexValue, 16> values{};
};

} // namespace regs

namespace regs::gt {

// Graphics flush control
//
// A write invalidates the system agent TLBs after GTT entries have changed, before the CPU or the
// display engine use the new pages.
//
// SNB: IHD-OS-V1 Pt3-05 11, 1.2.21 MI_UPDATE_GTT, p. 126
// IVB: IHD-OS-V1 Pt3-05 12, 1.2.21 MI_UPDATE_GTT, p. 191
struct GFX_FLSH_CNTL : Register<GFX_FLSH_CNTL> {
	static constexpr Gens gens = SNB | IVB;
	static constexpr auto addresses = at(0x101008);

	// Any value flushes; lil writes 1 here.
	struct Flush : Field<bool, bit(0)> {};

	using fields = FieldList<Flush>;
};

static_assert(check<GFX_FLSH_CNTL>());

#pragma mark - Identification and wake-up

// The version of a GT's IP, e.g. 30.00 for Xe3
//
// PTL: regs/xe_gt_regs.h, GMD_ID
struct GMD_ID : Register<GMD_ID> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per<GtType>({0xD8C, 0x380D8C});

	struct Architecture : Field<uint16_t, bits(31, 22)> {};
	struct Release : Field<uint8_t, bits(21, 14)> {};
	// The stepping: A0 is 0, B0 is 4, with minor steppings in between.
	//
	// PTL: xe_step.c, xe_step_gmdid_get()
	struct Revision : Field<uint8_t, bits(5, 0)> {};

	using fields = FieldList<Architecture, Release, Revision>;
};

// Keeps a domain awake, so that its registers can be accessed, while any of the bits is set
//
// PTL: regs/xe_gt_regs.h, FORCEWAKE_GT and FORCEWAKE_RENDER
struct FORCEWAKE : Register<FORCEWAKE> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = per<ForceWakeDomain>({0xA188, 0xA278});

	// The bit of the kernel's driver.
	struct Kernel : Field<bool, bit(0)> {};

	using fields = FieldList<Kernel>;
};

// The requests of FORCEWAKE that have taken effect
//
// PTL: regs/xe_gt_regs.h, FORCEWAKE_ACK_GT_MTL and FORCEWAKE_ACK_RENDER
struct FORCEWAKE_ACK : Register<FORCEWAKE_ACK> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per<ForceWakeDomain>({0xDFC, 0xD84});

	struct Kernel : Field<bool, bit(0)> {};

	using fields = FieldList<Kernel>;
};

// The frequency of the GT's reference clock
//
// PTL: regs/xe_gt_regs.h, RPM_CONFIG0
struct RPM_CONFIG0 : Register<RPM_CONFIG0> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0xD00);

	enum class Crystal : uint8_t {
		Mhz24 = 0,
		Mhz19_2 = 1,
		Mhz38_4 = 2,
		Mhz25 = 3,
	};

	struct CrystalClock : Field<Crystal, bits(5, 3)> {};
	// Timestamps count the crystal clock divided by 2^(3 - CtcShift).
	struct CtcShift : Field<uint8_t, bits(2, 1)> {};

	using fields = FieldList<CrystalClock, CtcShift>;
};

// Four writes of 0 make the writes before them reach the hardware
//
// PTL: xe_mmio.c, mmio_flush_pending_writes(), Wa_15015404425
struct WRITE_FLUSH : Register<WRITE_FLUSH> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::WO;
	static constexpr auto addresses = at(0x130030);
};

// How deep the GT sleeps while it is idle and nobody keeps it awake; with all bits clear, not at
// all
//
// PTL: regs/xe_gt_regs.h, RC_CONTROL
struct RC_CONTROL : Register<RC_CONTROL> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xA090);
};

// The sleep state that software requests, if RC_CONTROL leaves that to software
//
// PTL: regs/xe_gt_regs.h, RC_STATE
struct RC_STATE : Register<RC_STATE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xA094);
};

static_assert(
    check<GMD_ID, FORCEWAKE, FORCEWAKE_ACK, RPM_CONFIG0, WRITE_FLUSH, RC_CONTROL, RC_STATE>()
);

#pragma mark - Steering

// Some registers have several instances at the same address, e.g. one per DSS. Writes go to all of
// them and reads to the one that MCR_SELECTOR selects.
//
// PTL: xe_gt_mcr.c

// Guards MCR_SELECTOR against the firmware
//
// PTL: regs/xe_gt_regs.h, STEER_SEMAPHORE
struct STEER_SEMAPHORE : Register<STEER_SEMAPHORE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xFD0);

	// Reads as 1 if the read took the semaphore; writing 1 gives it back.
	struct Acquired : Field<bool, bit(0)> {};

	using fields = FieldList<Acquired>;
};

// PTL: regs/xe_gt_regs.h, MTL_MCR_SELECTOR
struct MCR_SELECTOR : Register<MCR_SELECTOR> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xFD4);

	// Whether writes go to all instances.
	struct Multicast : Field<bool, bit(31)> {};
	struct Group : Field<uint8_t, bits(12, 8)> {};
	struct Instance : Field<uint8_t, bits(3, 0)> {};

	using fields = FieldList<Multicast, Group, Instance>;
};

static_assert(check<STEER_SEMAPHORE, MCR_SELECTOR>());

#pragma mark - Fuses

// PTL: regs/xe_gt_regs.h, XEHP_FUSE4
struct FUSE4 : Register<FUSE4> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0x9114);

	// Whether compute work can only be preempted between thread groups.
	struct MidThreadPreemptionDisabled : Field<bool, bit(20)> {};

	using fields = FieldList<MidThreadPreemptionDisabled>;
};

// PTL: regs/xe_gt_regs.h, MIRROR_FUSE3
struct MIRROR_FUSE3 : Register<MIRROR_FUSE3> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0x9118);

	// A bit per L3 node.
	struct Nodes : Field<uint16_t, bits(31, 16)> {};

	using fields = FieldList<Nodes>;
};

// PTL: regs/xe_gt_regs.h, MIRROR_L3BANK_ENABLE
struct MIRROR_L3BANK_ENABLE : Register<MIRROR_L3BANK_ENABLE> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0x9130);

	// A bit per L3 bank of each node.
	struct Banks : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Banks>;
};

// PTL: regs/xe_gt_regs.h, XELP_EU_ENABLE
struct EU_ENABLE : Register<EU_ENABLE> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0x9134);

	// A bit per EU of each DSS.
	struct Eus : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Eus>;
};

// The DSS that the 3D pipeline can use
//
// PTL: regs/xe_gt_regs.h, XELP_GT_GEOMETRY_DSS_ENABLE, XE2_GT_GEOMETRY_DSS_1 and _2
struct GEOMETRY_DSS_ENABLE : Register<GEOMETRY_DSS_ENABLE> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per<DssFuse>({0x913C, 0x9150, 0x9154});

	struct Dss : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Dss>;
};

// The DSS that compute shaders can use
//
// PTL: regs/xe_gt_regs.h, XEHP_GT_COMPUTE_DSS_ENABLE, XEHPC_GT_COMPUTE_DSS_ENABLE_EXT and
// XE2_GT_COMPUTE_DSS_2
struct COMPUTE_DSS_ENABLE : Register<COMPUTE_DSS_ENABLE> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per<DssFuse>({0x9144, 0x9148, 0x914C});

	struct Dss : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Dss>;
};

// The memory that holds the metadata of compressed memory
//
// PTL: regs/xe_gt_regs.h, XE2_FLAT_CCS_BASE_RANGE_LOWER
struct FLAT_CCS_BASE_RANGE_LOWER : Register<FLAT_CCS_BASE_RANGE_LOWER> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0x8800);

	// Whether the firmware has reserved it.
	struct Enable : Field<bool, bit(0)> {};

	using fields = FieldList<Enable>;
};

static_assert(check<
              FUSE4,
              MIRROR_FUSE3,
              MIRROR_L3BANK_ENABLE,
              EU_ENABLE,
              GEOMETRY_DSS_ENABLE,
              COMPUTE_DSS_ENABLE,
              FLAT_CCS_BASE_RANGE_LOWER>());

#pragma mark - Caching

// An entry of the PAT: how accesses to a page are cached
//
// PTL: xe_pat.c, _PAT_INDEX() and XE2_PAT()
struct PAT_INDEX : Register<PAT_INDEX> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = [] {
		Addresses<PatIndex, index_count<PatIndex>> out{};
		for (uint32_t i = 0; i < out.size(); i++)
			out.offsets[i] = i < 8 ? 0x4800 + 4 * i : 0x4848 + 4 * (i - 8);
		return out;
	}();

	enum class L3 : uint8_t {
		WriteBack = 0,
		// Written back at the latest when a frame is shown.
		TransientDisplay = 1,
		Uncached = 3,
	};
	enum class L4 : uint8_t {
		WriteBack = 0,
		WriteThrough = 1,
		Uncached = 3,
	};
	enum class Coherency : uint8_t {
		None = 0,
		// The GPU snoops the CPU's caches.
		OneWay = 2,
		// The CPU snoops the GPU's caches as well.
		TwoWay = 3,
	};

	struct NoPromote : Field<bool, bit(10)> {};
	struct Compressed : Field<bool, bit(9)> {};
	struct L3Class : Field<uint8_t, bits(7, 6)> {};
	struct L3Policy : Field<L3, bits(5, 4)> {};
	struct L4Policy : Field<L4, bits(3, 2)> {};
	struct CoherencyMode : Field<Coherency, bits(1, 0)> {};

	using fields = FieldList<NoPromote, Compressed, L3Class, L3Policy, L4Policy, CoherencyMode>;
};

// The PAT entry of accesses that the IOMMU translates by itself
//
// PTL: xe_pat.c, _PAT_ATS
struct PAT_ATS : Like<PAT_ATS, PAT_INDEX> {
	static constexpr auto addresses = at(0x47FC);
};

// An entry of the MOCS table
//
// PTL: regs/xe_gt_regs.h, XEHP_GLOBAL_MOCS(), and xe_mocs.c
struct GLOB_MOCS : Register<GLOB_MOCS> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<MocsIndex>(0x4000).stride(4);

	// Whether the entry applies instead of the page's PAT entry.
	struct IgnorePat : Field<bool, bit(8)> {};
	struct L3Class : Field<uint8_t, bits(7, 6)> {};
	struct L3Policy : Field<PAT_INDEX::L3, bits(5, 4)> {};
	struct L4Policy : Field<PAT_INDEX::L4, bits(3, 2)> {};

	using fields = FieldList<IgnorePat, L3Class, L3Policy, L4Policy>;
};

// PTL: regs/xe_gt_regs.h, XE2_GAMREQSTRM_CTRL
struct GAMREQSTRM_CTRL : Register<GAMREQSTRM_CTRL> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x4194);

	// Lets compressed memory be one-way coherent.
	struct CompressedOneWay : Field<bool, bit(15)> {};

	using fields = FieldList<CompressedOneWay>;
};

// PTL: regs/xe_gt_regs.h, XE2_GAMWALK_CTRL_3D
struct GAMWALK_CTRL : Register<GAMWALK_CTRL> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x47E4);

	// As GAMREQSTRM_CTRL::CompressedOneWay, which it has to match.
	struct CompressedOneWay : Field<bool, bit(14)> {};

	using fields = FieldList<CompressedOneWay>;
};

static_assert(check<PAT_INDEX, PAT_ATS, GLOB_MOCS, GAMREQSTRM_CTRL, GAMWALK_CTRL>());

#pragma mark - Tuning and workarounds

// Most of these fields only have a name, as Linux does not say what they do.

// PTL: regs/xe_gt_regs.h, STATELESS_COMPRESSION_CTRL
struct STATELESS_COMPRESSION_CTRL : Register<STATELESS_COMPRESSION_CTRL> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x4148);

	struct UnifiedFormat : Field<uint8_t, bits(3, 0)> {};

	using fields = FieldList<UnifiedFormat>;
};

// PTL: regs/xe_gt_regs.h, CHICKEN_RASTER_2
struct CHICKEN_RASTER_2 : Register<CHICKEN_RASTER_2> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0x6208);

	struct TbimrFastClip : Field<bool, bit(5)> {};

	using fields = FieldList<TbimrFastClip>;
};

// PTL: regs/xe_gt_regs.h, FF_MODE
struct FF_MODE : Register<FF_MODE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x6210);

	struct DisableTePatchControl : Field<bool, bit(4)> {};

	using fields = FieldList<DisableTePatchControl>;
};

// PTL: regs/xe_gt_regs.h, VFLSKPD
struct VFLSKPD : Register<VFLSKPD> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0x62A8);
};

// PTL: regs/xe_gt_regs.h, XEHP_COMMON_SLICE_CHICKEN4
struct COMMON_SLICE_CHICKEN4 : Register<COMMON_SLICE_CHICKEN4> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0x7300);

	struct SbePushConstantBehindFix : Field<bool, bit(12)> {};
	struct HardwareFiltering : Field<bool, bit(5)> {};

	using fields = FieldList<SbePushConstantBehindFix, HardwareFiltering>;
};

// PTL: regs/xe_gt_regs.h, XEHP_SLICE_COMMON_ECO_CHICKEN1
struct SLICE_COMMON_ECO_CHICKEN1 : Register<SLICE_COMMON_ECO_CHICKEN1> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0x731C);

	struct FastClearValignFix : Field<bool, bit(13)> {};

	using fields = FieldList<FastClearValignFix>;
};

// PTL: regs/xe_gt_regs.h, CCCHKNREG1
struct CCCHKNREG1 : Register<CCCHKNREG1> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x8828);

	struct L3CompressionControl : Field<bool, bit(23)> {};
	struct CompressionPerfFix : Field<bool, bit(18)> {};

	using fields = FieldList<L3CompressionControl, CompressionPerfFix>;
};

// PTL: regs/xe_gt_regs.h, L3SQCREG2
struct L3SQCREG2 : Register<L3SQCREG2> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xB104);

	// Reads 256 bytes of compressed memory at a time.
	struct CompressedReadOverfetch : Field<bool, bit(20)> {};

	using fields = FieldList<CompressedReadOverfetch>;
};

// PTL: regs/xe_gt_regs.h, L3SQCREG3
struct L3SQCREG3 : Register<L3SQCREG3> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xB108);

	struct CompressedPartialWriteOverfetch : Field<bool, bit(28)> {};

	using fields = FieldList<CompressedPartialWriteOverfetch>;
};

// PTL: regs/xe_gt_regs.h, XEHP_L3SQCREG5
struct L3SQCREG5 : Register<L3SQCREG5> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xB158);

	struct PwmTimerInitialValue : Field<uint16_t, bits(9, 0)> {};

	using fields = FieldList<PwmTimerInitialValue>;
};

// PTL: regs/xe_guc_regs.h, GUC_INTR_CHICKEN
struct GUC_INTR_CHICKEN : Register<GUC_INTR_CHICKEN> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xC50C);

	struct DisableSignalingEngines : Field<bool, bit(1)> {};

	using fields = FieldList<DisableSignalingEngines>;
};

// PTL: regs/xe_gt_regs.h, HALF_SLICE_CHICKEN7
struct HALF_SLICE_CHICKEN7 : Register<HALF_SLICE_CHICKEN7> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0xE194);

	struct DisableClearOptimization : Field<bool, bit(6)> {};

	using fields = FieldList<DisableClearOptimization>;
};

// PTL: regs/xe_gt_regs.h, TDL_TSL_CHICKEN
struct TDL_TSL_CHICKEN : Register<TDL_TSL_CHICKEN> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0xE4C4);

	struct DisableResourceCheckSpr : Field<bool, bit(6)> {};

	using fields = FieldList<DisableResourceCheckSpr>;
};

// PTL: regs/xe_gt_regs.h, RT_CTRL
struct RT_CTRL : Register<RT_CTRL> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xE530);

	struct DisableNullQuery : Field<bool, bit(10)> {};

	using fields = FieldList<DisableNullQuery>;
};

// PTL: regs/xe_gt_regs.h, TDL_CHICKEN
struct TDL_CHICKEN : Register<TDL_CHICKEN> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0xE5F4);

	struct DisableQidWaitForThreadNotRun : Field<bool, bit(12)> {};
	struct DisableEuStallSampling : Field<bool, bit(5)> {};

	using fields = FieldList<DisableQidWaitForThreadNotRun, DisableEuStallSampling>;
};

static_assert(check<
              STATELESS_COMPRESSION_CTRL,
              CHICKEN_RASTER_2,
              FF_MODE,
              VFLSKPD,
              COMMON_SLICE_CHICKEN4,
              SLICE_COMMON_ECO_CHICKEN1,
              CCCHKNREG1,
              L3SQCREG2,
              L3SQCREG3,
              L3SQCREG5,
              GUC_INTR_CHICKEN,
              HALF_SLICE_CHICKEN7,
              TDL_TSL_CHICKEN,
              RT_CTRL,
              TDL_CHICKEN>());

#pragma mark - Engines

// The registers that all engines have follow each other in the same way, from a different address
// on for each engine.
//
// PTL: regs/xe_engine_regs.h, RENDER_RING_BASE, BLT_RING_BASE and XEHPC_BCS8_RING_BASE
constexpr auto per_engine(uint32_t offset) {
	return per<Engine>({0x2000 + offset, 0x22000 + offset, 0x3EE000 + offset});
}

// PTL: regs/xe_engine_regs.h, RING_PSMI_CTL
struct RING_PSMI_CTL : Register<RING_PSMI_CTL> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = per_engine(0x50);

	struct DisableSemaphoreIdleMessage : Field<bool, bit(12)> {};

	using fields = FieldList<DisableSemaphoreIdleMessage>;
};

// PTL: regs/xe_engine_regs.h, RING_PWRCTX_MAXCNT
struct RING_PWRCTX_MAXCNT : Register<RING_PWRCTX_MAXCNT> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per_engine(0x54);

	// How long the engine is idle before it may power down, in 640 ns.
	struct IdleWaitTime : Field<uint32_t, bits(19, 0)> {};

	using fields = FieldList<IdleWaitTime>;
};

// PTL: regs/xe_engine_regs.h, RING_IDLEDLY
struct RING_IDLEDLY : Register<RING_IDLEDLY> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per_engine(0x23C);

	struct InhibitSwitchUntilPreempted : Field<bool, bit(31)> {};
	// How long the engine waits before it reports that it is idle, in 8 periods of its timestamps.
	struct IdleDelay : Field<uint32_t, bits(20, 0)> {};

	using fields = FieldList<InhibitSwitchUntilPreempted, IdleDelay>;
};

// Lets batches of the render engine access a register that is reserved for the driver otherwise
//
// PTL: regs/xe_engine_regs.h, RING_FORCE_TO_NONPRIV
struct RCS_FORCE_TO_NONPRIV : Register<RCS_FORCE_TO_NONPRIV> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<NonPrivSlot>(0x24D0).stride(4);

	enum class Mode : uint8_t {
		ReadWrite = 0,
		Read = 1,
		Write = 2,
	};

	struct Deny : Field<bool, bit(30)> {};
	struct AccessMode : Field<Mode, bits(29, 28)> {};
	struct Address : Field<uint32_t, bits(25, 2).in_place()> {};
	// The slot covers 4^Range registers.
	struct Range : Field<uint8_t, bits(1, 0)> {};

	using fields = FieldList<Deny, AccessMode, Address, Range>;
};

// The address of the engine's status page
//
// PTL: regs/xe_engine_regs.h, RING_HWS_PGA
struct RING_HWS_PGA : Register<RING_HWS_PGA> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per_engine(0x80);
};

// The interrupts that the engine does not raise
//
// PTL: regs/xe_engine_regs.h, RING_IMR
struct RING_IMR : Register<RING_IMR> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per_engine(0xA8);
};

// The interrupts that the engine does not report in its status page
//
// PTL: regs/xe_engine_regs.h, RING_HWSTAM
struct RING_HWSTAM : Register<RING_HWSTAM> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per_engine(0x98);

	struct Masked : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Masked>;
};

// The MOCS entries of the commands that do not name one
//
// PTL: regs/xe_engine_regs.h, RING_CMD_CCTL
struct RING_CMD_CCTL : Register<RING_CMD_CCTL> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = per_engine(0xC4);

	struct WriteMocs : Field<uint8_t, bits(13, 8)> {};
	struct ReadMocs : Field<uint8_t, bits(6, 1)> {};

	using fields = FieldList<WriteMocs, ReadMocs>;
};

// PTL: regs/xe_engine_regs.h, CSFE_CHICKEN1
struct RING_CSFE_CHICKEN1 : Register<RING_CSFE_CHICKEN1> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = per_engine(0xD4);

	struct PriorityMemoryRead : Field<bool, bit(7)> {};

	using fields = FieldList<PriorityMemoryRead>;
};

// PTL: regs/xe_engine_regs.h, GFX_MODE
struct RING_GFX_MODE : Register<RING_GFX_MODE> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = per_engine(0x29C);

	// Contexts are submitted as lists rather than through ring registers.
	struct DisableLegacyMode : Field<bool, bit(3)> {};

	using fields = FieldList<DisableLegacyMode>;
};

// PTL: regs/xe_gt_regs.h, RCU_MODE
struct RCU_MODE : Register<RCU_MODE> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0x14800);

	// Whether compute engines can use the DSS as well.
	struct ComputeEngines : Field<bool, bit(0)> {};

	using fields = FieldList<ComputeEngines>;
};

// PTL: regs/xe_engine_regs.h, CS_CHICKEN1
struct RCS_CS_CHICKEN1 : Register<RCS_CS_CHICKEN1> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0x2580);

	// Where compute work can be preempted.
	enum class Level : uint8_t {
		MidThread = 0,
		ThreadGroup = 1,
		Command = 2,
	};

	struct ComputePreemption : Field<Level, bits(2, 1)> {};

	using fields = FieldList<ComputePreemption>;
};

// What the engine is doing. Linux only reports these registers when the engine hangs.

// The ring from which the engine reads commands: its end and its start, both as offsets
//
// PTL: regs/xe_engine_regs.h, RING_TAIL
struct RING_TAIL : Register<RING_TAIL> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x30);
};

// PTL: regs/xe_engine_regs.h, RING_HEAD
struct RING_HEAD : Register<RING_HEAD> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x34);
};

// ... its address, and its size
//
// PTL: regs/xe_engine_regs.h, RING_START
struct RING_START : Register<RING_START> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x38);
};

// PTL: regs/xe_engine_regs.h, RING_CTL
struct RING_CTL : Register<RING_CTL> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x3C);
};

// The command that the engine executes, and its address
//
// PTL: regs/xe_engine_regs.h, RING_IPEHR
struct RING_IPEHR : Register<RING_IPEHR> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x68);
};

// PTL: regs/xe_engine_regs.h, RING_ACTHD
struct RING_ACTHD : Register<RING_ACTHD> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x74);
};

// PTL: regs/xe_engine_regs.h, RING_ACTHD_UDW
struct RING_ACTHD_HIGH : Register<RING_ACTHD_HIGH> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x5C);
};

// Which units of the engine are done
//
// PTL: regs/xe_engine_regs.h, RING_INSTDONE
struct RING_INSTDONE : Register<RING_INSTDONE> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x6C);
};

// The errors that the engine has reported and those that it sees now
//
// PTL: regs/xe_engine_regs.h, RING_EIR
struct RING_EIR : Register<RING_EIR> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0xB0);
};

// PTL: regs/xe_engine_regs.h, RING_ESR
struct RING_ESR : Register<RING_ESR> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0xB8);
};

// The context that the engine executes
//
// PTL: regs/xe_engine_regs.h, RING_CURRENT_LRCA
struct RING_CURRENT_LRCA : Register<RING_CURRENT_LRCA> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x240);
};

// The clock of the engine, and for how long it has executed the current context, both in ticks of
// the GT's timestamps
//
// PTL: regs/xe_engine_regs.h, RING_TIMESTAMP
struct RING_TIMESTAMP : Register<RING_TIMESTAMP> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x358);
};

// PTL: regs/xe_engine_regs.h, RING_TIMESTAMP_UDW
struct RING_TIMESTAMP_HIGH : Register<RING_TIMESTAMP_HIGH> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x35C);
};

// PTL: regs/xe_engine_regs.h, RING_CTX_TIMESTAMP
struct RING_CTX_TIMESTAMP : Register<RING_CTX_TIMESTAMP> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x3A8);
};

// PTL: regs/xe_engine_regs.h, RING_CTX_TIMESTAMP_UDW
struct RING_CTX_TIMESTAMP_HIGH : Register<RING_CTX_TIMESTAMP_HIGH> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = per_engine(0x3AC);
};

static_assert(check<
              RING_PSMI_CTL,
              RING_PWRCTX_MAXCNT,
              RING_IDLEDLY,
              RCS_FORCE_TO_NONPRIV,
              RING_HWS_PGA,
              RING_IMR,
              RING_HWSTAM,
              RING_CMD_CCTL,
              RING_CSFE_CHICKEN1,
              RING_GFX_MODE,
              RCU_MODE,
              RCS_CS_CHICKEN1,
              RING_TAIL,
              RING_HEAD,
              RING_START,
              RING_CTL,
              RING_IPEHR,
              RING_ACTHD,
              RING_ACTHD_HIGH,
              RING_INSTDONE,
              RING_EIR,
              RING_ESR,
              RING_CURRENT_LRCA,
              RING_TIMESTAMP,
              RING_TIMESTAMP_HIGH,
              RING_CTX_TIMESTAMP,
              RING_CTX_TIMESTAMP_HIGH>());

} // namespace regs::gt
