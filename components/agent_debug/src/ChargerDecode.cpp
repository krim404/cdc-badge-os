/**
 * \file ChargerDecode.cpp
 * \brief Decoding of BQ25895 register values (datasheet SLUSC88C, register map).
 */

#include "ChargerDecode.h"

#include <algorithm>

namespace cdc::agent_debug {

/** \brief Register addresses. */
static constexpr uint8_t kReg00 = 0x00;
static constexpr uint8_t kReg02 = 0x02;
static constexpr uint8_t kReg03 = 0x03;
static constexpr uint8_t kReg04 = 0x04;
static constexpr uint8_t kReg05 = 0x05;
static constexpr uint8_t kReg06 = 0x06;
static constexpr uint8_t kReg07 = 0x07;
static constexpr uint8_t kReg0B = 0x0B;
static constexpr uint8_t kReg0D = 0x0D;
static constexpr uint8_t kReg0E = 0x0E;
static constexpr uint8_t kReg0F = 0x0F;
static constexpr uint8_t kReg10 = 0x10;
static constexpr uint8_t kReg11 = 0x11;
static constexpr uint8_t kReg12 = 0x12;
static constexpr uint8_t kReg13 = 0x13;

/** \brief Single-bit masks. */
static constexpr uint8_t kBit0 = 0x01;
static constexpr uint8_t kBit2 = 0x04;
static constexpr uint8_t kBit3 = 0x08;
static constexpr uint8_t kBit4 = 0x10;
static constexpr uint8_t kBit5 = 0x20;
static constexpr uint8_t kBit6 = 0x40;
static constexpr uint8_t kBit7 = 0x80;

/** \brief Field masks. */
static constexpr uint8_t kMask2 = 0x03;
static constexpr uint8_t kMask3 = 0x07;
static constexpr uint8_t kMask4 = 0x0F;
static constexpr uint8_t kMask6 = 0x3F;
static constexpr uint8_t kMask7 = 0x7F;

/** \brief Bit positions of the fields that do not start at bit 0. */
static constexpr unsigned kSysMinShift = 1;
static constexpr unsigned kIprechgShift = 4;
static constexpr unsigned kVregShift = 2;
static constexpr unsigned kWatchdogShift = 4;
static constexpr unsigned kChgTimerShift = 1;
static constexpr unsigned kVbusStatShift = 5;
static constexpr unsigned kChrgStatShift = 3;
static constexpr unsigned kChrgFaultShift = 4;

/** \brief REG00 EN_ILIM: the ILIM pin limits the input current. */
static constexpr uint8_t kEnIlim = kBit6;

/** \brief REG02 CONV_START: set by the host, cleared by the chip after a conversion. */
static constexpr uint8_t kConvStart = kBit7;

/** \brief Offsets and step sizes in mA, mV or thousandths of a percent. */
static constexpr int32_t kIinlimOffsetMa = 100;
static constexpr int32_t kIinlimStepMa = 50;
static constexpr int32_t kSysMinOffsetMv = 3000;
static constexpr int32_t kSysMinStepMv = 100;
static constexpr int32_t kIchgStepMa = 64;
static constexpr int32_t kIprechgOffsetMa = 64;
static constexpr int32_t kIprechgStepMa = 64;
static constexpr int32_t kItermOffsetMa = 64;
static constexpr int32_t kItermStepMa = 64;
static constexpr int32_t kVregOffsetMv = 3840;
static constexpr int32_t kVregStepMv = 16;
static constexpr int32_t kVindpmOffsetMv = 2600;
static constexpr int32_t kVindpmStepMv = 100;
static constexpr int32_t kBatvOffsetMv = 2304;
static constexpr int32_t kBatvStepMv = 20;
static constexpr int32_t kVbusvOffsetMv = 2600;
static constexpr int32_t kVbusvStepMv = 100;
static constexpr int32_t kIchgrStepMa = 50;
static constexpr int32_t kTspctOffsetMilli = 21000;
static constexpr int32_t kTspctStepMilli = 465;

/** \brief Limits the chip applies to register codes outside its range. */
static constexpr int32_t kIchgMaxMa = 5056;
static constexpr int32_t kVregMaxMv = 4608;
static constexpr int32_t kVindpmMinMv = 3900;

/** \brief REG07 WATCHDOG[1:0] timeout in seconds; 0 means disabled. */
static constexpr int32_t kWatchdogSeconds[] = {0, 40, 80, 160};

/** \brief REG07 CHG_TIMER[1:0] fast charge safety timer in hours. */
static constexpr int32_t kChargeTimerHours[] = {5, 8, 12, 20};

/** \brief REG0B VBUS_STAT[2:0] names. */
static const char* const kVbusStatNames[] = {
    "NONE", "SDP", "CDP", "DCP", "MAXCHARGE", "UNKNOWN", "NONSTD", "OTG",
};

/** \brief REG0B CHRG_STAT[1:0] names. */
static const char* const kChrgStatNames[] = {"NOT_CHARGING", "PRE", "FAST", "DONE"};

/** \brief Byte positions inside ChargerSample words. */
static constexpr unsigned kByte1 = 8;
static constexpr unsigned kByte2 = 16;
static constexpr unsigned kByte3 = 24;
static constexpr uint32_t kByteMask = 0xFF;

static void flag(core::JsonWriter& w, const char* name, uint8_t reg, uint8_t mask) {
    w.key(name);
    w.boolean((reg & mask) != 0);
}

static void value(core::JsonWriter& w, const char* name, int32_t v) {
    w.key(name);
    w.num(v);
}

/** \brief REG00 IINLIM[5:0] in mA. */
static int32_t iinlimMa(uint8_t reg00) {
    return kIinlimOffsetMa + (reg00 & kMask6) * kIinlimStepMa;
}

/** \brief REG04 ICHG[6:0] in mA. */
static int32_t ichgMa(uint8_t reg04) {
    return std::min((reg04 & kMask7) * kIchgStepMa, kIchgMaxMa);
}

SleepGuard debugSleepGuard(const uint8_t* regs, bool force) {
    if (force) return SleepGuard::Allowed;
    if (!regs) return SleepGuard::ChargerUnreadable;
    return iinlimMa(regs[kReg00]) <= kDebugSleepMaxIinlimMa ? SleepGuard::Allowed
                                                            : SleepGuard::InputNotLimited;
}

ChargerSample packChargerSample(const uint8_t* regs) {
    ChargerSample s;
    s.a = regs[kReg00] | (uint32_t{regs[kReg02]} << kByte1) |
          (uint32_t{regs[kReg04]} << kByte2) | (uint32_t{regs[kReg07]} << kByte3);
    s.b = regs[kReg0B] | (uint32_t{regs[kReg0E]} << kByte1) |
          (uint32_t{regs[kReg11]} << kByte2) | (uint32_t{regs[kReg12]} << kByte3);
    return s;
}

bool chargerSampleChanged(const ChargerSample& previous, const ChargerSample& current) {
    const uint32_t configMask = ~(uint32_t{kConvStart} << kByte1);
    return ((previous.a ^ current.a) & configMask) != 0 ||
           ((previous.b ^ current.b) & kByteMask) != 0;
}

void writeChargerSampleJson(core::JsonWriter& w, const ChargerSample& sample) {
    const uint8_t r00 = sample.a & kByteMask;
    value(w, "ichg_ma", ichgMa((sample.a >> kByte2) & kByteMask));
    value(w, "iinlim_ma", iinlimMa(r00));
    flag(w, "en_ilim", r00, kEnIlim);
}

void writeChargerJson(core::JsonWriter& w, const uint8_t* regs, bool faultRead) {
    w.key("regs");
    w.beginArray();
    for (uint8_t i = 0; i < kChargerRegCount; ++i) {
        if (i == kChargerFaultReg && !faultRead) w.null();
        else w.num(regs[i]);
    }
    w.endArray();

    const uint8_t r00 = regs[kReg00];
    flag(w, "en_hiz", r00, kBit7);
    flag(w, "en_ilim", r00, kEnIlim);
    value(w, "iinlim_ma", iinlimMa(r00));

    const uint8_t r02 = regs[kReg02];
    flag(w, "conv_start", r02, kConvStart);
    flag(w, "conv_rate", r02, kBit6);
    flag(w, "ico_en", r02, kBit4);
    flag(w, "hvdcp_en", r02, kBit3);
    flag(w, "maxc_en", r02, kBit2);
    flag(w, "auto_dpdm_en", r02, kBit0);

    const uint8_t r03 = regs[kReg03];
    flag(w, "otg_config", r03, kBit5);
    flag(w, "chg_config", r03, kBit4);
    value(w, "sys_min_mv", kSysMinOffsetMv + ((r03 >> kSysMinShift) & kMask3) * kSysMinStepMv);

    value(w, "ichg_ma", ichgMa(regs[kReg04]));

    const uint8_t r05 = regs[kReg05];
    value(w, "iprechg_ma", kIprechgOffsetMa + ((r05 >> kIprechgShift) & kMask4) * kIprechgStepMa);
    value(w, "iterm_ma", kItermOffsetMa + (r05 & kMask4) * kItermStepMa);

    value(w, "vreg_mv",
          std::min(kVregOffsetMv + ((regs[kReg06] >> kVregShift) & kMask6) * kVregStepMv, kVregMaxMv));

    const uint8_t r07 = regs[kReg07];
    flag(w, "en_term", r07, kBit7);
    value(w, "watchdog_s", kWatchdogSeconds[(r07 >> kWatchdogShift) & kMask2]);
    flag(w, "en_timer", r07, kBit3);
    value(w, "chg_timer_h", kChargeTimerHours[(r07 >> kChgTimerShift) & kMask2]);

    const uint8_t r0b = regs[kReg0B];
    w.key("vbus_stat");
    w.str(kVbusStatNames[(r0b >> kVbusStatShift) & kMask3]);
    w.key("chrg_stat");
    w.str(kChrgStatNames[(r0b >> kChrgStatShift) & kMask2]);
    flag(w, "pg", r0b, kBit2);
    flag(w, "vsys_min_reg", r0b, kBit0);

    if (faultRead) {
        const uint8_t r0c = regs[kChargerFaultReg];
        w.key("fault");
        w.beginObject();
        flag(w, "watchdog", r0c, kBit7);
        flag(w, "boost", r0c, kBit6);
        value(w, "chrg", (r0c >> kChrgFaultShift) & kMask2);
        flag(w, "bat", r0c, kBit3);
        value(w, "ntc", r0c & kMask3);
        w.endObject();
    }

    value(w, "vindpm_mv",
          std::max(kVindpmOffsetMv + (regs[kReg0D] & kMask7) * kVindpmStepMv, kVindpmMinMv));

    const uint8_t r13 = regs[kReg13];
    flag(w, "vdpm_active", r13, kBit7);
    flag(w, "idpm_active", r13, kBit6);
    value(w, "idpm_lim_ma", iinlimMa(r13));

    w.key("adc");
    w.beginObject();
    value(w, "batv_mv", kBatvOffsetMv + (regs[kReg0E] & kMask7) * kBatvStepMv);
    value(w, "sysv_mv", kBatvOffsetMv + (regs[kReg0F] & kMask7) * kBatvStepMv);
    value(w, "tspct_milli", kTspctOffsetMilli + (regs[kReg10] & kMask7) * kTspctStepMilli);
    flag(w, "vbus_good", regs[kReg11], kBit7);
    value(w, "vbusv_mv", kVbusvOffsetMv + (regs[kReg11] & kMask7) * kVbusvStepMv);
    value(w, "ichgr_ma", (regs[kReg12] & kMask7) * kIchgrStepMa);
    w.endObject();
}

}  // namespace cdc::agent_debug
