#pragma once

// Registers of the GuC, the microcontroller of the GT that schedules the engines, and of the GT's
// frequency control.
//
// PTL: Linux v7.3, drivers/gpu/drm/xe/ (cited per register)

#include <array>
#include <stdint.h>

#include "regs/base.hpp"

namespace regs {

// The parameters that the GuC's firmware reads at its start, and where it leaves its messages.
enum class GucScratch : uint8_t {};

template <>
struct IndexValues<GucScratch> {
	static constexpr std::array<IndexValue, 16> values{};
};

// The registers of a message between the driver and the GuC.
enum class GucMessage : uint8_t {};

template <>
struct IndexValues<GucMessage> {
	static constexpr std::array<IndexValue, 4> values{};
};

// The two ends of a transfer of the GuC's DMA engine.
enum class GucDmaEnd : uint8_t { Source, Destination };

template <>
struct IndexValues<GucDmaEnd> {
	static constexpr IndexValue values[] = {{"source", PTL}, {"destination", PTL}};
};

} // namespace regs

namespace regs::guc {

#pragma mark - Reset and status

// Resets parts of the GT; the bits clear once that is done
//
// PTL: regs/xe_gt_regs.h, GDRST
struct GDRST : Register<GDRST> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x941C);

	struct Guc : Field<bool, bit(3)> {};

	using fields = FieldList<Guc>;
};

// PTL: regs/xe_guc_regs.h, GUC_STATUS
struct GUC_STATUS : Register<GUC_STATUS> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0xC000);

	// What the firmware does, once it runs.
	//
	// PTL: abi/guc_errors_abi.h, enum xe_guc_load_status
	enum class Firmware : uint8_t {
		DeviceMismatch = 0x02,
		PreproductionMismatch = 0x03,
		InvalidGucType = 0x04,
		HwconfigStart = 0x05,
		HwconfigError = 0x07,
		BootromMismatch = 0x08,
		DpcError = 0x60,
		Exception = 0x70,
		InvalidInitData = 0x71,
		InvalidMpuData = 0x73,
		InvalidSaveRestoreList = 0x74,
		InvalidWorkaround = 0x75,
		InvalidFeature = 0x76,
		Ready = 0xF0,
	};

	// What the boot ROM does, which checks and starts the firmware.
	//
	// PTL: abi/guc_errors_abi.h, enum xe_bootrom_load_status
	enum class Bootrom : uint8_t {
		NoKeyFound = 0x13,
		ProductionKeyCheckFailed = 0x2B,
		SignatureCheckFailed = 0x50,
		PavpcFailed = 0x73,
		WopcmFailed = 0x74,
		LoadLocationFailed = 0x75,
		JumpFailed = 0x77,
		Rc6ContextFailed = 0x79,
		IncorrectMpuMap = 0x7A,
		Exception = 0x7E,
	};

	struct Authentication : Field<uint8_t, bits(31, 30)> {};
	struct Core : Field<uint8_t, bits(18, 16)> {};
	struct FirmwareState : Field<Firmware, bits(15, 8)> {};
	struct BootromState : Field<Bootrom, bits(7, 1)> {};
	struct InReset : Field<bool, bit(0)> {};

	using fields = FieldList<Authentication, Core, FirmwareState, BootromState, InReset>;
};

// PTL: regs/xe_guc_regs.h, BOOT_HASH_CHK
struct GUC_BOOT_HASH_CHK : Register<GUC_BOOT_HASH_CHK> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0xC010);

	// Whether the boot ROM has accepted a firmware.
	struct FirmwareValid : Field<bool, bit(31)> {};

	using fields = FieldList<FirmwareValid>;
};

// What the boot ROM read from the header of the firmware
//
// PTL: regs/xe_guc_regs.h, GUC_HEADER_INFO
struct GUC_HEADER_INFO : Register<GUC_HEADER_INFO> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0xC014);
};

// PTL: regs/xe_guc_regs.h, GUC_SRAM_STATUS
struct GUC_SRAM_STATUS : Register<GUC_SRAM_STATUS> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0xC398);

	// Not 0 while the GuC saves or restores its SRAM.
	struct Handling : Field<uint8_t, bits(8, 7)> {};

	using fields = FieldList<Handling>;
};

// PTL: regs/xe_guc_regs.h, GUC_MAX_IDLE_COUNT
struct GUC_MAX_IDLE_COUNT : Register<GUC_MAX_IDLE_COUNT> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xC3E4);

	// Keeps the GuC from saving its SRAM when it is idle; a reset clears this.
	struct DisableIdleFlow : Field<bool, bit(31)> {};

	using fields = FieldList<DisableIdleFlow>;
};

static_assert(check<
              GDRST,
              GUC_STATUS,
              GUC_BOOT_HASH_CHK,
              GUC_HEADER_INFO,
              GUC_SRAM_STATUS,
              GUC_MAX_IDLE_COUNT>());

#pragma mark - Load

// The part of the WOPCM, memory that the firmware reserved for the microcontrollers, that the GuC
// uses. Both registers can only be written once.

// PTL: regs/xe_guc_regs.h, GUC_WOPCM_SIZE
struct GUC_WOPCM_SIZE : Register<GUC_WOPCM_SIZE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xC050);

	struct Size : Field<uint32_t, bits(31, 12).in_place()> {};
	struct Locked : Field<bool, bit(0)> {};

	using fields = FieldList<Size, Locked>;
};

// PTL: regs/xe_guc_regs.h, DMA_GUC_WOPCM_OFFSET
struct GUC_WOPCM_OFFSET : Register<GUC_WOPCM_OFFSET> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xC340);

	struct Offset : Field<uint32_t, bits(31, 14).in_place()> {};
	struct Valid : Field<bool, bit(0)> {};

	using fields = FieldList<Offset, Valid>;
};

// PTL: regs/xe_guc_regs.h, GUC_SHIM_CONTROL
struct GUC_SHIM_CONTROL : Register<GUC_SHIM_CONTROL> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xC064);

	struct Mocs : Field<uint8_t, bits(27, 24)> {};
	struct ClockGating : Field<bool, bit(15)> {};
	struct ReadCacheForWopcm : Field<bool, bit(10)> {};
	struct ReadCacheForSram : Field<bool, bit(9)> {};
	struct ReadCache : Field<bool, bit(1)> {};

	using fields = FieldList<Mocs, ClockGating, ReadCacheForWopcm, ReadCacheForSram, ReadCache>;
};

// PTL: regs/xe_guc_regs.h, SOFT_SCRATCH()
struct GUC_SOFT_SCRATCH : Register<GUC_SOFT_SCRATCH> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<GucScratch>(0xC180).stride(4);
};

// The address of the firmware's signature, if that does not fit into the 64 registers from here on
//
// PTL: regs/xe_guc_regs.h, UOS_RSA_SCRATCH()
struct GUC_RSA_ADDRESS : Register<GUC_RSA_ADDRESS> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xC200);

	struct Address : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Address>;
};

// PTL: regs/xe_guc_regs.h, DMA_ADDR_0_LOW and DMA_ADDR_1_LOW
struct GUC_DMA_ADDRESS_LOW : Register<GUC_DMA_ADDRESS_LOW> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<GucDmaEnd>({0xC300, 0xC308});

	struct Address : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Address>;
};

// PTL: regs/xe_guc_regs.h, DMA_ADDR_0_HIGH and DMA_ADDR_1_HIGH
struct GUC_DMA_ADDRESS_HIGH : Register<GUC_DMA_ADDRESS_HIGH> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<GucDmaEnd>({0xC304, 0xC30C});

	enum class Space : uint8_t { Wopcm = 7, Gtt = 8 };

	struct AddressSpace : Field<Space, bits(20, 16)> {};

	using fields = FieldList<AddressSpace>;
};

// PTL: regs/xe_guc_regs.h, DMA_COPY_SIZE
struct GUC_DMA_SIZE : Register<GUC_DMA_SIZE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xC310);

	struct Bytes : Field<uint32_t, bits(31, 0)> {};

	using fields = FieldList<Bytes>;
};

// PTL: regs/xe_guc_regs.h, DMA_CTRL
struct GUC_DMA_CTRL : Register<GUC_DMA_CTRL> {
	static constexpr Gens gens = PTL;
	static constexpr bool masked = true;
	static constexpr auto addresses = at(0xC314);

	// Whether the transfer is a firmware of the GuC, which starts afterwards.
	struct Firmware : Field<bool, bit(4)> {};
	// Clears once the transfer is done.
	struct Start : Field<bool, bit(0)> {};

	using fields = FieldList<Firmware, Start>;
};

// PTL: regs/xe_guc_regs.h, GT_PM_CONFIG
struct GT_PM_CONFIG : Register<GT_PM_CONFIG> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x13816C);

	struct Doorbells : Field<bool, bit(0)> {};

	using fields = FieldList<Doorbells>;
};

// The power management interrupts that the GuC does not get
//
// PTL: regs/xe_gt_regs.h, PMINTRMSK
struct PMINTRMSK : Register<PMINTRMSK> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xA168);

	// The GuC's timer.
	struct AratExpired : Field<bool, bit(9)> {};

	using fields = FieldList<AratExpired>;
};

// PTL: regs/xe_guc_regs.h, DIST_DBS_POPULATED
struct DIST_DBS_POPULATED : Register<DIST_DBS_POPULATED> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0xD08);

	// The doorbells per SQIDI, less 1.
	struct DoorbellsPerSqidi : Field<uint8_t, bits(23, 16)> {};

	using fields = FieldList<DoorbellsPerSqidi>;
};

static_assert(check<
              GUC_WOPCM_SIZE,
              GUC_WOPCM_OFFSET,
              GUC_SHIM_CONTROL,
              GUC_SOFT_SCRATCH,
              GUC_RSA_ADDRESS,
              GUC_DMA_ADDRESS_LOW,
              GUC_DMA_ADDRESS_HIGH,
              GUC_DMA_SIZE,
              GUC_DMA_CTRL,
              GT_PM_CONFIG,
              PMINTRMSK,
              DIST_DBS_POPULATED>());

#pragma mark - Communication

// Tells the GuC about a message
//
// PTL: regs/xe_guc_regs.h, GUC_HOST_INTERRUPT
struct GUC_HOST_INTERRUPT : Register<GUC_HOST_INTERRUPT> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::WO;
	static constexpr auto addresses = at(0x1901F0);
};

// A request to the GuC, and then its response
//
// PTL: regs/xe_guc_regs.h, VF_SW_FLAG()
struct GUC_MESSAGE : Register<GUC_MESSAGE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<GucMessage>(0x190240).stride(4);
};

// Writing both invalidates what the GuC has cached of the GTT.

// PTL: regs/xe_guc_regs.h, PVC_GUC_TLB_INV_DESC0
struct GUC_TLB_INV_DESC0 : Register<GUC_TLB_INV_DESC0> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xCF7C);

	struct Valid : Field<bool, bit(0)> {};

	using fields = FieldList<Valid>;
};

// PTL: regs/xe_guc_regs.h, PVC_GUC_TLB_INV_DESC1
struct GUC_TLB_INV_DESC1 : Register<GUC_TLB_INV_DESC1> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xCF80);

	struct Invalidate : Field<bool, bit(6)> {};

	using fields = FieldList<Invalidate>;
};

// What virtual functions can do. Reading it has no effect of its own.
//
// PTL: regs/xe_regs.h, VF_CAP_REG
struct VF_CAPABILITIES : Register<VF_CAPABILITIES> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0x1901F8);
};

static_assert(
    check<GUC_HOST_INTERRUPT, GUC_MESSAGE, GUC_TLB_INV_DESC0, GUC_TLB_INV_DESC1, VF_CAPABILITIES>()
);

#pragma mark - Frequency

// These registers give frequencies in 50/3 MHz.

// PTL: regs/xe_gt_regs.h, MTL_MIRROR_TARGET_WP1
struct GT_FREQUENCY : Register<GT_FREQUENCY> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0xC60);

	struct Actual : Field<uint16_t, bits(8, 0)> {};

	using fields = FieldList<Actual>;
};

// PTL: regs/xe_gt_regs.h, RPNSWREQ
struct GT_FREQUENCY_REQUEST : Register<GT_FREQUENCY_REQUEST> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xA008);

	struct Requested : Field<uint16_t, bits(31, 23)> {};

	using fields = FieldList<Requested>;
};

// PTL: regs/xe_gt_regs.h, RP_CONTROL
struct RP_CONTROL : Register<RP_CONTROL> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0xA024);

	enum class SoftwareMode : uint8_t { Disabled = 0, Enabled = 2 };

	// Whether the hardware follows GT_FREQUENCY_REQUEST when the driver writes it.
	struct SoftwareRequests : Field<SoftwareMode, bits(10, 9)> {};

	using fields = FieldList<SoftwareRequests>;
};

// PTL: regs/xe_regs.h, MTL_RP_STATE_CAP
struct RP_STATE_CAP : Register<RP_STATE_CAP> {
	static constexpr Gens gens = PTL;
	static constexpr Access access = Access::RO;
	static constexpr auto addresses = at(0x138000);

	struct Lowest : Field<uint16_t, bits(24, 16)> {};
	struct Highest : Field<uint16_t, bits(8, 0)> {};

	using fields = FieldList<Lowest, Highest>;
};

static_assert(check<GT_FREQUENCY, GT_FREQUENCY_REQUEST, RP_CONTROL, RP_STATE_CAP>());

} // namespace regs::guc
