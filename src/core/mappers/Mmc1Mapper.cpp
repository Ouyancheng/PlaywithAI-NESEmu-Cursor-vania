#include "Mmc1Mapper.hpp"

#include <algorithm>

namespace nes {

Mmc1Mapper::Mmc1Mapper(int prgBanks, int chrBanks, Mirroring defaultMirroring)
    : prgBanks_(prgBanks),
      chrBanks_(chrBanks),
      mirroring_(defaultMirroring),
      fixedMirroring_(defaultMirroring == Mirroring::FourScreen) {
    reset();
}

void Mmc1Mapper::reset() {
    prgRamEnabled_ = true;
    shift_ = 0x10;
    control_ = 0x0c;
    chrBank0_ = 0;
    chrBank1_ = 0;
    prgBank_ = 0;
    wroteThisCycle_ = false;
    consecutiveWrite_ = false;
}

void Mmc1Mapper::clockCpu() {
    consecutiveWrite_ = wroteThisCycle_;
    wroteThisCycle_ = false;
}

void Mmc1Mapper::commit(u16 address, u8 value) {
    value &= 0x1f;
    switch ((address >> 13) & 0x03) {
    case 0:
        control_ = value;
        if (fixedMirroring_) {
            break;
        }
        switch (control_ & 0x03) {
        case 0: mirroring_ = Mirroring::SingleScreenLower; break;
        case 1: mirroring_ = Mirroring::SingleScreenUpper; break;
        case 2: mirroring_ = Mirroring::Vertical; break;
        case 3: mirroring_ = Mirroring::Horizontal; break;
        }
        break;
    case 1:
        chrBank0_ = value;
        break;
    case 2:
        chrBank1_ = value;
        break;
    default:
        prgBank_ = value;
        prgRamEnabled_ = (value & 0x10) == 0;
        break;
    }
}

u32 Mmc1Mapper::prgBankCount() const {
    return static_cast<u32>(std::max(1, prgBanks_));
}

u32 Mmc1Mapper::prgBankWindow(u32 bank) const {
    const u32 count = prgBankCount();
    bank &= 0x0f;
    if (count > 16) {
        bank = ((chrBank0_ & 0x10) ? 16u : 0u) | bank;
    }
    return bank % count;
}

u32 Mmc1Mapper::fixedLastPrgBank() const {
    const u32 count = prgBankCount();
    return count > 16 ? prgBankWindow(0x0f) : count - 1;
}

u32 Mmc1Mapper::chrBankCount4k() const {
    return static_cast<u32>(std::max(1, chrBanks_) * 2);
}

u32 Mmc1Mapper::mapChrAddress(u16 address) const {
    const u32 bankCount4k = chrBankCount4k();
    if (control_ & 0x10) {
        const u32 bank = (address < 0x1000 ? chrBank0_ : chrBank1_) % bankCount4k;
        return bank * 0x1000 + (address & 0x0fff);
    }
    const u32 bank = (chrBank0_ & 0x1e) % bankCount4k;
    return bank * 0x1000 + (address & 0x1fff);
}

bool Mmc1Mapper::cpuMapRead(u16 address, u32& mapped, u8& data) {
    if (address >= 0x6000 && address <= 0x7fff) {
        data = prgRamEnabled_ ? prgRam_[address & 0x1fff] : 0xff;
        mapped = kMapperHandled;
        return true;
    }
    if (address < 0x8000) {
        return false;
    }
    // SEROM/SHROM boards leave 32 KB of PRG unbanked. Without NES 2.0 submapper
    // data, treat 32 KB (and smaller) images the same way.
    if (prgBanks_ <= 2) {
        mapped = address & 0x7fff;
        return true;
    }
    const u8 mode = (control_ >> 2) & 0x03;
    const u32 prg = prgBank_ & 0x0f;
    if (mode <= 1) {
        const u32 bank = prgBankWindow(prg & 0x0e);
        mapped = bank * 0x4000 + (address & 0x7fff);
    } else if (mode == 2) {
        mapped = (address < 0xc000)
            ? (prgBankWindow(0) * 0x4000 + (address & 0x3fff))
            : (prgBankWindow(prg) * 0x4000 + (address & 0x3fff));
    } else {
        mapped = (address < 0xc000)
            ? (prgBankWindow(prg) * 0x4000 + (address & 0x3fff))
            : (fixedLastPrgBank() * 0x4000 + (address & 0x3fff));
    }
    return true;
}

bool Mmc1Mapper::cpuMapWrite(u16 address, u32& mapped, u8 data) {
    if (address >= 0x6000 && address <= 0x7fff) {
        if (prgRamEnabled_) {
            prgRam_[address & 0x1fff] = data;
        }
        mapped = kMapperHandled;
        return true;
    }
    if (address < 0x8000) {
        return false;
    }

    // Consecutive-cycle writes ignore D0, but a bit-7 reset is never ignored.
    // The CPU also issues both RMW writes during one instruction clock, so a
    // second write before the next mapper CPU clock is treated the same way.
    const bool ignoreShift = consecutiveWrite_ || wroteThisCycle_;
    wroteThisCycle_ = true;
    if (data & 0x80) {
        shift_ = 0x10;
        control_ |= 0x0c;
        return false;
    }
    if (ignoreShift) {
        return false;
    }

    const bool complete = (shift_ & 1u) != 0;
    shift_ = static_cast<u8>((shift_ >> 1u) | ((data & 1u) << 4u));
    if (complete) {
        commit(address, shift_);
        shift_ = 0x10;
    }
    return false;
}

bool Mmc1Mapper::ppuMapRead(u16 address, u32& mapped, u8&) {
    if (address >= 0x2000) {
        return false;
    }
    mapped = mapChrAddress(address);
    return true;
}

bool Mmc1Mapper::ppuMapWrite(u16 address, u32& mapped, u8) {
    if (address >= 0x2000 || chrBanks_ != 0) {
        return false;
    }
    mapped = mapChrAddress(address);
    return true;
}

} // namespace nes
