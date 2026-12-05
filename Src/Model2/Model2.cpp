/**
 ** Supermodel
 ** A Sega Model Series Arcade Emulator.
 **
 ** This file is part of Supermodel.
 **
 ** Supermodel is free software: you can redistribute it and/or modify it under
 ** the terms of the GNU General Public License as published by the Free
 ** Software Foundation, either version 3 of the License, or (at your option)
 ** any later version.
 **
 ** Supermodel is distributed in the hope that it will be useful, but WITHOUT
 ** ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 ** FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 ** more details.
 **
 ** You should have received a copy of the GNU General Public License along
 ** with Supermodel.  If not, see <http://www.gnu.org/licenses/>.
 **/

/*
 * Model2.cpp
 *
 * Sega Model 2A-CRX board, from MAME's model2.cpp (memory map, coprocessor,
 * geometrizer ports, interrupts, timers, I/O). See Model2.h.
 *
 * Based on original work by R. Belmont, Olivier Galibert, ElSemi, Angelo
 * Salese and Matthew Daniels in MAME. Portions Copyright (c) R. Belmont,
 * Olivier Galibert, ElSemi, Angelo Salese and Matthew Daniels, used under the
 * BSD 3-Clause License: see Docs/README.txt.
 */

#include "Model2.h"
#include "../../Tests/IndyLocalCollisionHistory.h"
#include "../../Tests/IndyFrameInputs.h"
#include "Network/Online/Indy500.h"
#include "Network/Games/Indy500/RelayEeprom.h"
#include "Network/Games/Srallyc/RelayEeprom.h"
#include "Network/Games/Daytona/RelayBackup.h"
#include "Network/Online/Sgt24h.h"
#include "Network/Games/Sgt24h/RelayEeprom.h"
#include <zlib.h>
#include "Model3/SoundBoard.h"
#include "Model3/DSB.h"
#include "Model1/Model1SoundBoard.h"
#include "ROMSet.h"
#include "BlockFile.h"
#include "Inputs/Inputs.h"
#include "OSD/Logger.h"
#include "OSD/Video.h"
#include "Graphics/SuperAA.h"
#include "Util/Format.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <functional>
#include <cstring>
#include <iostream>
#include <set>

// A second sound board (Model 1's) mixed into the SCSP board's frame through
// its DSB hook: the Model 2 board sends it commands, resets it and saves it
namespace
{
  class Model1SoundMixer : public CDSB
  {
  public:
    explicit Model1SoundMixer(CModel1SoundBoard *board) : m_board(board) {}
    void SendCommand(UINT8) override {}
    void RunFrame(float *audioL, float *audioR, int numSamples) override { m_board->MixFrameInto(audioL, audioR, numSamples); }
    void Reset(void) override {}
    void SaveState(CBlockFile *) override {}
    void LoadState(CBlockFile *) override {}
    Result Init(const UINT8 *, const UINT8 *) override { return Result::OKAY; }
  private:
    CModel1SoundBoard *m_board;
  };
}

namespace
{
  // Time units of 1.25 ns (800 MHz): an i960 cycle (25 MHz) is 32, a TGP
  // cycle (50 MHz / 3) 48, a SHARC cycle (32 MHz) 25. The screen is System
  // 24's: 16 MHz pixel clock, 656 pixels by 424 lines (MAME: "might not be
  // accurate for Model 2").
  constexpr int I960_TIME = 32;
  constexpr int TGP_TIME = 48;
  constexpr int SHARC_TIME = 25;
  constexpr int TGPX4_TIME = 40;            // 20 MHz
  constexpr int LINE_TIME = 32800;          // 656 / 16 MHz = 41 us
  constexpr int TOTAL_LINES = 424;
  constexpr int VBLANK_LINE = 384;
  constexpr int QUANTUM = 64 * I960_TIME;   // how far one CPU may run ahead of the other
  constexpr int UART_TIME = 1600;           // UART clock 500 kHz

  constexpr int SCREEN_WIDTH = 496;
  constexpr int SCREEN_HEIGHT = 384;

  // INDY 500 Twin Rev A (newer), the actual flag/"start your engines"
  // screen after transmission choice and before the rolling intro.
  constexpr uint32_t INDY_ENTRY_PC = 0x2e968;
  constexpr uint32_t INDY_FLAG_TIMER = 0x53c2c4, INDY_FLAG_TIMER_READ_PC = 0xbec14;
  constexpr uint32_t INDY_MODE = 0x3c288, INDY_SUBMODE = 0x3c284, INDY_FLAG_PHASE = 0xebf68;
  constexpr uint32_t INDY_PHASE = 0x440a8, INDY_CAR_PHASE = 0x3c730, INDY_PLAYING = 0x441d4;
  constexpr uint32_t INDY_GO_HUD = 0xee584, INDY_COURSE = 0x441d8;
  constexpr uint32_t INDY_RACE_COUNT = 0x44168, INDY_RACE_ROWS = 0x44170;
  constexpr uint32_t INDY_RX_ROW = 0x21c0;
  constexpr uint32_t INDY_ACTOR_BASE = 0x53c7a0, INDY_ACTOR_STRIDE = 0x1e4;
  constexpr uint32_t INDY_POSE_RX_PC = 0xab36c;
  constexpr uint32_t INDY_DRAW_X_PC = 0xec70, INDY_DRAW_Z_PC = 0xec78, INDY_DRAW_YAW_PC = 0xedec;
  // Daytona USA Rev A: the race-start store to workRAM 0x1090. The ROM
  // stores the next state value into 1090 at PC 0x197c (stob instruction,
  // address operand 0x1090 at 0x1980). The race begins when 1090
  // transitions from 0x00080000 (start-your-engines) to 0x00100000.
  // The barrier gates this store: on Wait it skips the instruction (1090
  // stays at 0x00080000); on Release it lets the store execute (race starts).
  constexpr uint32_t DAYTONA_ENTRY_PC = 0x197c;
  constexpr uint32_t DAYTONA_CHOOSE_STATE = 0x1090;
  constexpr uint32_t DAYTONA_CHOOSE_FLAG = 0x10f8;
  constexpr uint32_t INDY_LOCAL_ACTOR = 0x3c79c;
  constexpr uint32_t INDY_MAX_TRACE_ROWS = 80000;

  int IndyActorIndex(uint32_t address)
  {
    if (address<INDY_ACTOR_BASE || address>=INDY_ACTOR_BASE+INDY_ACTOR_STRIDE*IndyMotion::MaxActors ||
        (address-INDY_ACTOR_BASE)%INDY_ACTOR_STRIDE != 0) return -1;
    return (address-INDY_ACTOR_BASE)/INDY_ACTOR_STRIDE;
  }

  float IndyFloat(uint32_t u)
  {
    float f;
    std::memcpy(&f,&u,4);
    return f;
  }

  uint32_t IndyFloatBits(float f)
  {
    uint32_t u;
    std::memcpy(&u,&f,4);
    return u;
  }

  uint32_t IndySharedWord(const CModel2Comm& comm,unsigned offset)
  {
    uint32_t v=0;
    for (unsigned j=0;j<4;++j) v |= uint32_t(comm.ReadShared(offset+j))<<(8*j);
    return v;
  }

  uint64_t IndyAuditUs()
  {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  }

  // Exact Twin/DX Rev C live program overlay: body transform, its second
  // draw path and the shadow translate. All these operands go to the drawing
  // matrix. Other CommRAM reads feed native physics, culling, HUD and sound.
  struct RallyDrawSite { uint32_t pc, ret, instruction; unsigned field; };
  constexpr RallyDrawSite RallyDrawSites[]={
    {0x5c2d20,0x5c38fc,0x90a45000,0x28}, {0x5c2d28,0x5c38fc,0x90b46008,0x30},
    {0x5c2d54,0x5c38fc,0x90ac601c,0x44},
    {0x5d09b0,0x5c30ac,0x90a41000,0x28}, {0x5d09b8,0x5c30ac,0x90b42008,0x30},
    {0x5d09e4,0x5c30ac,0x90a4201c,0x44},
    {0x5c2b7c,0x5c38fc,0x90ac5000,0x28}, {0x5c2b80,0x5c38fc,0x90b46008,0x30},
    {0x5c2bb4,0x5c38fc,0x90a4601c,0x44}
  };

  constexpr uint32_t PROGRAM_SIZE = 0x200000;
  constexpr uint32_t MAIN_DATA_SIZE = 0x2000000;

  template <class T> void WriteVector(CBlockFile *file, const std::vector<T> &v)
  {
    file->Write(v.data(), (uint32_t) (v.size() * sizeof(T)));
  }

  template <class T> void ReadVector(CBlockFile *file, std::vector<T> &v)
  {
    file->Read(v.data(), (uint32_t) (v.size() * sizeof(T)));
  }

  inline uint32_t Combine32(uint32_t old, uint32_t data, uint32_t mask)
  {
    return (old & ~mask) | (data & mask);
  }

  inline uint32_t Get32(const std::vector<uint8_t> &v, uint32_t offset)
  {
    uint32_t d;
    memcpy(&d, &v[offset], 4);
    return d;
  }

  inline void Put32(std::vector<uint8_t> &v, uint32_t offset, uint32_t data, uint32_t mask)
  {
    uint32_t d;
    memcpy(&d, &v[offset], 4);
    d = Combine32(d, data, mask);
    memcpy(&v[offset], &d, 4);
  }

  // A 16-bit device on the 32-bit bus: the halves of the dword are the words
  // at offset and offset + 1 (MAME splits the access the same way)
  template <class R> uint32_t Read16x2(uint32_t mask, R read)
  {
    uint32_t d = 0;
    if (mask & 0x0000FFFF)
      d |= read(0);
    if (mask & 0xFFFF0000)
      d |= uint32_t(read(1)) << 16;
    return d;
  }

  template <class W> void Write16x2(uint32_t data, uint32_t mask, W write)
  {
    if (mask & 0x0000FFFF)
      write(0, uint16_t(data), uint16_t(mask));
    if (mask & 0xFFFF0000)
      write(1, uint16_t(data >> 16), uint16_t(mask >> 16));
  }
}


/******************************************************************************
 Coprocessor (TGP)
******************************************************************************/

void CModel2::Halt(CPUID cpu)
{
  m_halted[cpu] = true;
}

// A halted CPU resumes at the time it was unblocked (the other CPU's exact
// time, part way through its slice)
void CModel2::Unhalt(CPUID cpu, int64_t time)
{
  m_halted[cpu] = false;
  m_time[cpu] = std::max(m_time[cpu], time);
  // 2B: the SHARC's slice was sized while the i960 was halted (to the end of
  // the line). Ended here, the i960 runs as soon as its result is ready, and
  // the next command comes back within a quantum, not a line later: Last
  // Bronx makes one round trip per command and ran at half speed.
  if (m_model2b && cpu == CPU_I960 && m_running == CPU_COPRO)
    m_sharc.EndSlice();
}

uint32_t CModel2::FIFOPop(CFIFO &fifo, CPUID reader, CPUID writer)
{
  int which = &fifo == &m_fifoIn ? 0 : 1;
  if (fifo.values.empty())
  {
    // MAME: the reader stalls (retries), and after a sync, if the FIFO is still
    // empty, it's halted until the next push. Here the sync is the scheduler
    // running the other CPU, so the reader is halted right away.
    if (reader == CPU_COPRO && m_model2b)
      return 0;                                       // the SHARC polls the empty flag
    if (reader == CPU_I960)
      m_i960.Stall();
    else if (m_model2c)
      m_tgpx4.Stall();
    else
      m_tgp.Stall();
    if (!m_emptyTriggered[which])
    {
      m_emptyTriggered[which] = true;
      Halt(reader);
    }
    return 0;
  }

  uint32_t t = fifo.values.front();
  fifo.values.pop_front();
  if (!fifo.extra.empty())
  {
    fifo.values.push_back(fifo.extra.front());
    fifo.extra.pop_front();
    if (fifo.extra.empty() && m_fullTriggered[which])
    {
      m_fullTriggered[which] = false;
      Unhalt(writer, Now(reader));
    }
  }
  UpdateSHARCFlags();
  return t;
}

void CModel2::FIFOPush(CFIFO &fifo, uint32_t value, CPUID writer, CPUID reader)
{
  int which = &fifo == &m_fifoIn ? 0 : 1;
  if (!fifo.extra.empty() || fifo.values.size() >= fifo.size)
  {
    // Overflow: kept, and the writer is halted until it drains (the SHARC
    // polls the full flag)
    fifo.extra.push_back(value);
    if (writer == CPU_COPRO && m_model2b)
      return;
    if (!m_fullTriggered[which])
    {
      m_fullTriggered[which] = true;
      Halt(writer);
      if (writer == CPU_COPRO && m_model2c)
        m_tgpx4.EndSlice();
      else if (writer == CPU_COPRO)
        m_tgp.AbortTimeslice();
    }
    return;
  }

  fifo.values.push_back(value);
  if (m_emptyTriggered[which])
  {
    m_emptyTriggered[which] = false;
    Unhalt(reader, Now(writer));
  }
  UpdateSHARCFlags();
}

// 2C: the TGPx4's FIFO ports
UINT32 CModel2::FIFOInPop()
{
  return FIFOPop(m_fifoIn, CPU_COPRO, CPU_I960);
}

void CModel2::FIFOOutPush(UINT32 data)
{
  FIFOPush(m_fifoOut, data, CPU_COPRO, CPU_I960);
}

// MAME's generic_fifo clear: emptied, a writer waiting for room resumes
void CModel2::FIFOInClear()
{
  m_fifoIn.values.clear();
  m_fifoIn.extra.clear();
  if (m_fullTriggered[0])
  {
    m_fullTriggered[0] = false;
    Unhalt(CPU_I960, Now(CPU_COPRO));
  }
}

void CModel2::FIFOOutClear()
{
  m_fifoOut.values.clear();
  m_fifoOut.extra.clear();
  if (m_fullTriggered[1])
  {
    m_fullTriggered[1] = false;
    Unhalt(CPU_COPRO, Now(CPU_COPRO));
  }
}

// 2B: the SHARC's flag inputs 0 (FIFO in empty) and 1 (FIFO out full)
void CModel2::UpdateSHARCFlags()
{
  if (!m_model2b)
    return;
  m_sharc.SetFlagInput(0, m_fifoIn.values.empty());
  m_sharc.SetFlagInput(1, m_fifoOut.values.size() >= m_fifoOut.size);
}

// copro_ctl1_w: bit 31 going high starts a program upload (the TGP is held),
// going low boots it
void CModel2::CoproCtlWrite(uint32_t data, uint32_t mask)
{
  if ((data ^ m_coproCtl) == 0x80000000)
  {
    if (data & 0x80000000)
    {
      DebugLog("Model 2: start copro upload\n");
      m_coproCount = 0;
      // (MAME's copro_halt() does nothing on 2C: the TGPx4 is only held from reset)
      if (!m_model2c)
        m_coproHeld = true;
      if (m_model2b)
        m_sharc.SetHalt(true);
    }
    else
    {
      DebugLog("Model 2: boot copro, %u dwords\n", m_coproCount);
      m_coproHeld = false;
      if (m_model2b)
      {
        m_sharc.SetHalt(false);     // MAME: the halt line is released, no reset
        // Debugging aid: "start,end" (hex) of the SHARC's program disassembled to the log
        unsigned start = 0, end = 0;
        if (const char *range = getenv("SUPERMODEL_MODEL2_SHARC_DISASM"))
          if (sscanf(range, "%x,%x", &start, &end) == 2)
            for (UINT32 pc = start; pc < end; pc++)
              InfoLog("SHARC %05X: %012llX %s\n", pc, (unsigned long long) m_sharc.ReadProgramWord(pc), m_sharc.Disassemble(pc).c_str());
      }
      else if (!m_model2c)
        m_tgp.Reset();
      m_time[CPU_COPRO] = std::max(m_time[CPU_COPRO], I960Now());
    }
  }
  m_coproCtl = Combine32(m_coproCtl, data, mask);
}

void CModel2::CoproFIFOWrite(uint32_t data)
{
  if (m_coproCtl & 0x80000000)
  {
    // the program: into the TGP's program RAM, or by host DMA into the SHARC
    if (m_model2b)
      m_sharc.ExternalDMAWrite(m_coproCount, data & 0xffff);
    else if (m_model2c)
    {
      // 64-bit words, the low half first
      uint64_t &w = m_tgpx4.GetProgramRAM()[(m_coproCount / 2) & (CMB86235::PROGRAM_WORDS - 1)];
      if (m_coproCount & 1)
        w = (w & 0xffffffffULL) | (UINT64(data) << 32);
      else
        w = (w & 0xffffffff00000000ULL) | data;
    }
    else
      m_tgpProgram[m_coproCount & 0xFFF] = data;
    m_coproCount++;
  }
  else
    FIFOPush(m_fifoIn, data, CPU_I960, CPU_COPRO);
}

uint32_t CModel2::copro_sincos_r(unsigned offset)
{
  uint32_t ang = m_coproSinCosBase + offset * 0x4000;
  uint32_t index = ang & 0x3fff;
  if (ang & 0x4000)
    index = std::min(0x4000 - int(index), 0x3fff);
  uint32_t result = m_coproTables[index];
  if (ang & 0x8000)
    result ^= 0x80000000;
  return result;
}

uint32_t CModel2::copro_inv_r(unsigned offset)
{
  uint32_t index = ((m_coproInvBase >> 9) & 0x3ffe) | (offset & 1);
  uint32_t result = m_coproTables[index | 0x8000];
  uint8_t bexp = (m_coproInvBase >> 23) & 0xff;
  uint8_t exp = (result >> 23) + (0x7f - bexp);
  result = (result & 0x007fffff) | (uint32_t(exp) << 23);
  if (m_coproInvBase & 0x80000000 && offset)
    result |= 0x80000000;
  return result;
}

uint32_t CModel2::copro_isqrt_r(unsigned offset)
{
  uint32_t index = 0x2000 ^ (((m_coproISqrtBase >> 10) & 0x3ffe) | (offset & 1));
  uint32_t result = m_coproTables[index | 0xc000];
  uint8_t bexp = (m_coproISqrtBase >> 24) & 0x7f;
  uint8_t exp = (result >> 23) + (0x3f - bexp);
  result = (result & 0x807fffff) | (uint32_t(exp) << 23);
  if (!(offset & 1))
    result &= 0x7fffffff;
  return result;
}

uint32_t CModel2::copro_atan_r()
{
  uint8_t ie = 0x88 - (m_coproAtanBase[3] >> 23);

  bool s0 = m_coproAtanBase[0] & 0x80000000;
  bool s1 = m_coproAtanBase[1] & 0x80000000;
  bool s2 = (m_coproAtanBase[0] & 0x7fffffff) <= (m_coproAtanBase[1] & 0x7fffffff);

  uint32_t im = m_coproAtanBase[3] & 0x7fffff;
  uint32_t index = ie <= 0x17 ? (im | 0x800000) >> ie : 0;
  if (index == 0x4000)
    index = 0x3fff;

  uint32_t result = m_coproTables[index | 0x4000];

  if (s0 ^ s1 ^ s2)
    result >>= 16;
  if (s2)
    result += 0x4000;
  if ((s0 && !s2) || (s1 && s2))
    result += 0x8000;

  return result & 0xffff;
}

// The banked window (I/O space 0000-FFFF while bank bits 22-23 are set):
// copro data ROM (bit 23) or buffer RAM (bit 22)
uint32_t CModel2::copro_tgp_memory_r(unsigned offset)
{
  uint32_t adr = (m_coproBank & 0xff0000) | offset;
  if (adr & 0x800000)
  {
    if (m_coproData.empty())
      return 0;
    return m_coproData[adr & ((uint32_t) m_coproData.size() - 1)];
  }
  if (adr & 0x400000)
    return m_bufferRAM[adr & 0x7fff];
  return 0;
}

void CModel2::copro_tgp_memory_w(unsigned offset, uint32_t data)
{
  uint32_t adr = (m_coproBank & 0xff0000) | offset;
  if (adr & 0x400000)
    m_bufferRAM[adr & 0x7fff] = data;
}

// TGP I/O space. In MAME the bank window is a view over the whole space: while
// it's selected it hides the table ports too.
UINT32 CModel2::ReadIO(UINT16 addr)
{
  if (m_coproBank & 0xc00000)
    return copro_tgp_memory_r(addr);
  if (addr >= 0x20 && addr <= 0x23)
    return copro_sincos_r(addr - 0x20);
  if (addr >= 0x24 && addr <= 0x27)
    return copro_atan_r();
  if (addr >= 0x28 && addr <= 0x29)
    return copro_inv_r(addr - 0x28);
  if (addr >= 0x2a && addr <= 0x2b)
    return copro_isqrt_r(addr - 0x2a);
  return 0;
}

void CModel2::WriteIO(UINT16 addr, UINT32 v)
{
  if (m_coproBank & 0xc00000)
    copro_tgp_memory_w(addr, v);
  else if (addr >= 0x20 && addr <= 0x23)
    m_coproSinCosBase = v;
  else if (addr >= 0x24 && addr <= 0x27)
  {
    m_coproAtanBase[addr - 0x24] = v;
    m_tgp.gpio0_w((m_coproAtanBase[0] & 0x7fffffff) <= (m_coproAtanBase[1] & 0x7fffffff));
  }
  else if (addr >= 0x28 && addr <= 0x29)
    m_coproInvBase = v;
  else if (addr >= 0x2a && addr <= 0x2b)
    m_coproISqrtBase = v;
}

// TGP register file ports: 1 = FIFO in, 2 = FIFO out, 3 = bank
UINT32 CModel2::ReadRF(UINT8 addr)
{
  if (addr == 1)
    return FIFOPop(m_fifoIn, CPU_COPRO, CPU_I960);
  return 0;
}

void CModel2::WriteRF(UINT8 addr, UINT32 v)
{
  if (addr == 2)
    FIFOPush(m_fifoOut, v, CPU_COPRO, CPU_I960);
  else if (addr == 3)
    m_coproBank = v;
}

// 2B SHARC data space (MAME's copro_sharc_map, word addresses): FIFO in, FIFO
// out, buffer RAM, copro data ROM
UINT32 CModel2::ReadData(UINT32 addr)
{
  if (m_model2c)
  {
    // MAME's copro_tgpx4_data_map: buffer RAM (mirrored), copro data ROM
    if (addr >= 0x400000 && addr < 0x800000)
      return m_bufferRAM[addr & 0x7fff];
    if (addr >= 0x800000 && addr < 0xa00000)
      return m_coproData.empty() ? 0 : m_coproData[(addr - 0x800000) & ((uint32_t) m_coproData.size() - 1)];
    return 0;
  }
  if (addr >= 0x0400000 && addr < 0x0c00000)
    return FIFOPop(m_fifoIn, CPU_COPRO, CPU_I960);
  if (addr >= 0x1400000 && addr < 0x1c00000)
    return m_bufferRAM[addr & 0x7fff];
  if (addr >= 0x1c00000 && addr < 0x1e00000)
    return m_coproData.empty() ? 0 : m_coproData[(addr - 0x1c00000) & ((uint32_t) m_coproData.size() - 1)];
  return 0;
}

void CModel2::WriteData(UINT32 addr, UINT32 data)
{
  if (m_model2c)
  {
    if (addr >= 0x400000 && addr < 0x800000)
      m_bufferRAM[addr & 0x7fff] = data;
    return;
  }
  if (addr >= 0x0c00000 && addr < 0x1400000)
    FIFOPush(m_fifoOut, data, CPU_COPRO, CPU_I960);
  else if (addr >= 0x1400000 && addr < 0x1c00000)
    m_bufferRAM[addr & 0x7fff] = data;
}


/******************************************************************************
 2B geometrizer, low level: the program the i960 uploads, run on a SHARC

 Worked out from Fighting Vipers' program (MAME never implemented this):
   400000 read    the display list, read from buffer RAM at the geometrizer
                  read address; jumps (bit 31) are followed where a command
                  word is read, as MAME's geo_parse does (data may have bit
                  31 set)
   410000 write   output to the z-sort/rasterizer (MAME's model2_3d_push; the
                  same words as MAME's simulation pushes, but command words
                  have FF in the top byte, which also ends polygon data)
   420000 write   slow polygon RAM (command 5, address bit 24 clear)
   430000 write   model address latch; 430001 read: the data there (bit 23:
                  polygon ROM, else slow polygon RAM; bit 24, fast polygon
                  RAM, is the SHARC's own memory); 430002 write: handshake
   FLAG0 in       frame sync: low, the program reads the display list; at
                  its end command it pads the output with FF000000 until
                  FLAG0 goes high, then pushes FF00000F and waits for low
 Here a frame runs at once where the simulation would parse the list.
******************************************************************************/

uint32_t CModel2::GeoFeed(bool command)
{
  for (int jumps = 0; jumps < 64; jumps++)
  {
    // a runaway list ends: the end command (with its check copies)
    if (++m_geoFeedCount > 0x40000)
      return 0x07800f0f;
    uint32_t word = m_bufferRAM[m_geoFeedAddress & 0x7fff];
    m_geoFeedAddress++;
    if (!command || !(word & 0x80000000))
      return word;
    m_geoFeedAddress = (word & 0x1ffff) / 4;
  }
  return 0x07800f0f;
}

UINT32 CModel2::GeoSHARCRead(UINT32 addr)
{
  if (addr >= 0x400000 && addr < 0x410000)
  {
    // A jump is only a jump where a command is read (data words may have bit
    // 31 set): Fighting Vipers' program reads commands, and only commands,
    // with R0 = DM(M0, I0)
    bool command = m_geoSharc.ReadProgramWord(m_geoSharc.GetPC()) == 0x403E00000000ULL;
    return GeoFeed(command);
  }
  if (addr == 0x430001)
  {
    if (m_geoROMAddress & 0x00800000)
      return m_polyROM[m_geoROMAddress & ((uint32_t) m_polyROM.size() - 1)];
    return m_geoPolyRAM[m_geoROMAddress & 0x7fff];
  }
  return 0;
}

void CModel2::GeoSHARCWrite(UINT32 addr, UINT32 data)
{
  if (addr >= 0x410000 && addr < 0x420000)
  {
    if (data == 0xff000000)
      m_geoEndSeen = true;
    else if (data == 0xff00000f)
      m_geoParked = true;
    m_video3d.RasterPush(data);
    m_geoOutCount++;
  }
  else if (addr >= 0x420000 && addr < 0x430000)
    m_geoPolyRAM[addr & 0x7fff] = data;
  else if (addr == 0x430000)
    m_geoROMAddress = data;
}

// Debugging aid: the simulation's rasterizer input against the program's. The
// known differences are allowed for: the program marks command words with FF
// (the simulation pushes the bare command), ends polygon data with the next
// command (the simulation with a zero attribute), and pads the frame end.
void CModel2::CompareGeometrizers(const std::vector<uint32_t> &a, const std::vector<uint32_t> &b)
{
  static const char *const names[16] = { "nop", "polygon", "?2", "window", "texture/log", "?5", "?6", "?7",
                                         "zsort", "?9", "?A", "?B", "?C", "?D", "?E", "?F" };
  uint64_t stats[5] = {}, perCommand[16][2] = {};
  size_t i = 0, j = 0;
  unsigned command = 0;
  bool logged = false;
  while (i < a.size() && j < b.size())
  {
    uint32_t x = a[i], y = b[j];
    if ((y >> 24) == 0xff && (y & 0xffffff) == x)
    {
      command = x & 15;
      stats[0]++;
      i++, j++;
      continue;
    }
    if (x == 0 && i + 1 < a.size() && a[i + 1] == 0 && (y >> 24) == 0xff)
    {
      i += 2;   // the simulation's end of polygon data
      continue;
    }
    if (x == 0 && (y >> 24) == 0xff)
    {
      i++;
      continue;
    }
    uint32_t d = x > y ? x - y : y - x;
    int k = d == 0 ? 0 : d <= 4 ? 1 : d <= 0x400 ? 2 : 3;
    {
      bool lumaWord = (x & 0x7fff) == 0 && (y & 0x7fff) == 0 && x < 0x1000000 && y < 0x1000000 && command == 1;
      bool afterLuma = i > 0 && (a[i - 1] & 0x7fff) == 0 && a[i - 1] < 0x1000000 && a[i - 1] >= 0x8000 && command == 1;
      if (d != 0)
      {
        if (lumaWord && ((x ^ y) & 0x800000))
          m_geoClass[0]++;                                // face flipped
        else if (lumaWord)
          m_geoClass[1 + (d > 0x8000)]++;                 // luma off by one / by more
        else if (afterLuma)
          m_geoClass[3 + (k == 3)]++;                     // LOD distance, small / large
        else
          m_geoClass[5 + (k == 3)]++;                     // other words (vertices...), small / large
      }
    }
    stats[k]++;
    if (k >= 2)
      perCommand[command][k - 2]++;
    if (k == 3 && !logged && !m_geoCompareLogged)
    {
      // context of the first large difference
      logged = true;
      std::string sa, sb;
      for (size_t n = i >= 12 ? i - 12 : 0; n < std::min(a.size(), i + 6); n++)
      {
        char w[16];
        snprintf(w, sizeof(w), n == i ? "[%08X] " : "%08X ", a[n]);
        sa += w;
      }
      for (size_t n = j >= 12 ? j - 12 : 0; n < std::min(b.size(), j + 6); n++)
      {
        char w[16];
        snprintf(w, sizeof(w), n == j ? "[%08X] " : "%08X ", b[n]);
        sb += w;
      }
      DebugLog("Geometrizer compare frame %llu, command %s, word %u: simulation %s\n", (unsigned long long) m_frameNumber, names[command], (unsigned) i, sa.c_str());
      DebugLog("Geometrizer compare frame %llu, command %s, word %u: program    %s\n", (unsigned long long) m_frameNumber, names[command], (unsigned) j, sb.c_str());
    }
    i++, j++;
  }
  // what is left: the program's frame end padding, or a real difference in length
  for (; j < b.size(); j++)
    if (b[j] != 0xff000000 && b[j] != 0xff00000f)
      stats[4]++;
  stats[4] += a.size() - i;
  if (logged)
    m_geoCompareLogged = true;
  for (int k = 0; k < 5; k++)
    m_geoCompareStats[k] += stats[k];
  if ((m_frameNumber % 600) == 0)
    DebugLog("Geometrizer compare classes to frame %llu: face flips %llu, luma +-1 %llu, luma more %llu, distance small %llu, distance large %llu, other small %llu, other large %llu\n",
      (unsigned long long) m_frameNumber, (unsigned long long) m_geoClass[0], (unsigned long long) m_geoClass[1], (unsigned long long) m_geoClass[2],
      (unsigned long long) m_geoClass[3], (unsigned long long) m_geoClass[4], (unsigned long long) m_geoClass[5], (unsigned long long) m_geoClass[6]);
  if ((m_frameNumber % 60) == 0)
  {
    std::string per;
    for (int c = 0; c < 16; c++)
      if (perCommand[c][0] || perCommand[c][1])
      {
        char w[64];
        snprintf(w, sizeof(w), " %s %llu/%llu", names[c], (unsigned long long) perCommand[c][0], (unsigned long long) perCommand[c][1]);
        per += w;
      }
    DebugLog("Geometrizer compare frame %llu: %u/%u words; this frame: exact %llu, 1-4 %llu, to 400 %llu, more %llu, unmatched %llu;%s; all frames: exact %llu, 1-4 %llu, to 400 %llu, more %llu, unmatched %llu\n",
      (unsigned long long) m_frameNumber, (unsigned) a.size(), (unsigned) b.size(),
      (unsigned long long) stats[0], (unsigned long long) stats[1], (unsigned long long) stats[2], (unsigned long long) stats[3], (unsigned long long) stats[4], per.c_str(),
      (unsigned long long) m_geoCompareStats[0], (unsigned long long) m_geoCompareStats[1], (unsigned long long) m_geoCompareStats[2],
      (unsigned long long) m_geoCompareStats[3], (unsigned long long) m_geoCompareStats[4]);
  }
}

void CModel2::RunGeometrizer()
{
  // Compare mode: the simulation first, its rasterizer input kept
  std::vector<uint32_t> hle, lle;
  std::function<void(uint32_t)> trace = m_video3d.m_pushTrace;
  if (m_geoCompare)
  {
    m_video3d.m_pushTrace = [&](uint32_t data) { hle.push_back(data); };
    m_video3d.GeoParse(m_geoReadAddress);
    m_video3d.m_pushTrace = [&](uint32_t data) { lle.push_back(data); };
  }

  // The geometrizer's own clock is not modelled: a frame runs here at once
  // (a 40 MHz geometrizer has 667000 cycles in a 60 Hz frame; this is a runaway guard)
  constexpr int SLICE = 2000, BUDGET = 4000000;
  m_video3d.RasterFrameStart();
  m_geoFeedAddress = (m_geoReadAddress & 0x1ffff) / 4;
  m_geoFeedCount = 0;

  // The display list: until the end command pads the output
  m_geoEndSeen = false;
  m_geoSharc.SetFlagInput(0, false);
  int listCycles = 0;
  for (; listCycles < BUDGET && !m_geoEndSeen && !m_geoSharc.IsFatalHalted(); listCycles += SLICE)
    m_geoSharc.Run(SLICE);

  // Frame sync: it ends the frame and waits for the next
  m_geoParked = false;
  m_geoSharc.SetFlagInput(0, true);
  for (int cycles = 0; cycles < BUDGET && !m_geoParked && !m_geoSharc.IsFatalHalted(); cycles += SLICE)
    m_geoSharc.Run(SLICE);
  m_geoSharc.Run(SLICE);
  if (m_geoCompare)
  {
    m_video3d.m_pushTrace = trace;
    CompareGeometrizers(hle, lle);
  }
  if (m_logIO && (m_frameNumber % 60) == 0)
    DebugLog("Model 2 geometrizer frame %llu: read %05X, %u words in, %u out, end %d after %d cycles, parked %d, PC %05X%s, MSGR3 (bad command) %08X\n", (unsigned long long) m_frameNumber,
      m_geoReadAddress, m_geoFeedCount, m_geoOutCount, m_geoEndSeen, listCycles, m_geoParked, m_geoSharc.GetPC(), m_geoSharc.IsFatalHalted() ? " (FATAL)" : "",
      m_geoSharc.ExternalIOPRead(0x0b));
  m_geoOutCount = 0;
}


/******************************************************************************
 Geometrizer ports
******************************************************************************/

void CModel2::GeoPush(uint32_t data)
{
  m_bufferRAM[(m_geoWriteAddress / 4) & 0x7fff] = data;
  m_geoWriteAddress += 4;
}

uint32_t CModel2::GeoRead(uint32_t offset)
{
  uint32_t address = offset * 4;
  if (address == 0x2008)
    return m_geoWriteAddress;
  if (address == 0x3008)
    return m_geoReadAddress;
  DebugLog("Model 2: geo_r %08X (PC %08X)\n", address, m_i960.GetPIP());
  return 0;
}

void CModel2::GeoWrite(uint32_t offset, uint32_t data)
{
  uint32_t address = offset * 4;
  if (address < 0x1000)
  {
    uint32_t function = (address >> 4) & 0x3f;
    if (data & 0x80000000)
      GeoPush((data & 0x800fffff) | (function << 23));
    else if ((address & 0xf) == 0)
    {
      uint32_t r = (data & 0x000fffff) | (function << 23);
      if (((address >> 4) & 0xc0) && function == 1)
        r |= ((address >> 10) & 3) << 29;   // eye mode, used by Sega Rally on car select
      GeoPush(r);
    }
  }
  else if (address == 0x1008)
    m_geoWriteAddress = data & 0xfffff;
  else if (address == 0x3008)
    m_geoReadAddress = data & 0xfffff;
  else
    DebugLog("Model 2: geo_w %08X = %08X\n", address, data);
}


/******************************************************************************
 Interrupts and timers
******************************************************************************/

void CModel2::IRQUpdate()
{
  m_i960.SetIRQLine(0, (m_intReq & 0x001) != 0);
  m_i960.SetIRQLine(1, (m_intReq & 0x002) != 0);
  m_i960.SetIRQLine(2, (m_intReq & 0x3fc) != 0);
  m_i960.SetIRQLine(3, (m_intReq & 0xc00) != 0);
}

// The mask takes effect at once, but the sound interrupt it may unmask is
// raised two cycles later (MAME: 80 ns, mamedev/mame PR 14645). Virtua Cop 2
// unmasks it at 5A570 and saves its sound queue count in the next instruction;
// taken in between, the handler sees the old count and the byte (a sound
// effect or a music command) is never sent.
void CModel2::IRQEnableWrite(uint32_t data, uint32_t mask)
{
  m_intEna = Combine32(m_intEna, data, mask);
  m_i960.CallAfterCycles(2, [this] { SoundReady(); });
}

// The sound interrupt is asserted if either RxRDY or TxRDY is active
void CModel2::SoundReady()
{
  const uint32_t line = 1 << 10;
  if ((m_uart.TxRdy() || m_uart.RxRdy()) && (m_intEna & line))
  {
    m_intReq |= line;
    IRQUpdate();
  }
}

// The i960's time, including what it has run of its current slice (the
// timers are read in busy-wait loops: MAME reads them at the exact time)
int64_t CModel2::I960Now() const
{
  return m_time[CPU_I960] + (m_running == CPU_I960 ? int64_t(m_i960.CyclesRun()) * I960_TIME : 0);
}

// Either CPU's time, including what it has run of its current slice
int64_t CModel2::Now(CPUID cpu) const
{
  if (cpu == CPU_I960)
    return I960Now();
  if (m_running != CPU_COPRO)
    return m_time[CPU_COPRO];
  if (m_model2c)
    return m_time[CPU_COPRO] + int64_t(m_tgpx4.CyclesRun()) * TGPX4_TIME;
  return m_time[CPU_COPRO] + (m_model2b ? int64_t(m_sharc.CyclesRun()) * SHARC_TIME : int64_t(m_tgp.CyclesRun()) * TGP_TIME);
}

// The timers count down at 25 MHz (i960 cycles) and raise IRQ 2 at 0
uint32_t CModel2::TimerRead(unsigned n)
{
  if (m_timerRun[n])
  {
    int64_t elapsed = (I960Now() - m_timerStart[n]) / I960_TIME;
    // Run out (MAME's callback would already have run and reloaded it, the
    // IRQ is raised after this slice by RunTimers())
    if (elapsed >= int64_t(m_timerOrig[n]))
      return 0xfffff;
    m_timerVal[n] = m_timerOrig[n] - (uint32_t) elapsed;
  }
  return m_timerVal[n];
}

void CModel2::TimerWrite(unsigned n, uint32_t data, uint32_t mask)
{
  m_timerVal[n] = Combine32(m_timerVal[n], data, mask);
  m_timerOrig[n] = m_timerVal[n];
  m_timerStart[n] = I960Now();
  m_timerRun[n] = true;

  // A count of 0 runs out at the write, not after this slice. Over Rev stops
  // a timer in its interrupt handler by writing 0 with that timer's interrupt
  // disabled, then enables it again: run out later, the timer interrupted
  // again and again, and each time the handler sent the same byte of its
  // sound command (timer 1 sends the second byte, timer 2 the third). The
  // repeated command started a looping sound over and over until all 32 of
  // the sound driver's voices were taken, and its voice allocation then
  // returned through a bad stack frame and crashed the sound 68000 (the
  // sound stuck in a loop at the start of the second race).
  if (m_timerOrig[n] == 0)
    TimerExpire(n);
}

// A timer reaches 0: IRQ 2 if enabled now, and it stops
void CModel2::TimerExpire(unsigned n)
{
  const uint32_t line = 1 << (n + 2);
  if (m_intEna & line)
  {
    m_intReq |= line;
    IRQUpdate();
  }
  m_timerVal[n] = 0xfffff;
  m_timerRun[n] = false;
}

void CModel2::RunTimers()
{
  for (unsigned n = 0; n < 4; n++)
  {
    if (!m_timerRun[n] || m_time[CPU_I960] - m_timerStart[n] < int64_t(m_timerOrig[n]) * I960_TIME)
      continue;
    TimerExpire(n);
  }
}


/******************************************************************************
 I/O (315-5649, EEPROM)
******************************************************************************/

void CModel2::EEPROMWrite(uint8_t data)
{
  m_ctrlMode = data & 1;
  m_eeprom.Write((data >> 6) & 1, (data >> 7) & 1, (data >> 5) & 1);
}

uint8_t CModel2::In0Read()
{
  uint8_t data = m_in[0];
  if (m_ctrlMode)
    return 0xc0 | (uint8_t(m_eeprom.Read() & 1) << 5) | 0x10 | (data & 0x0f);
  return data;
}

// Rail Chase 2's drive board (pneumatic seat), as MAME simulates it so
// that the game passes its boot check: port D acknowledges the command last
// written to port E
uint8_t CModel2::RailChase2DriveRead() const
{
  uint8_t cmd = m_io.portValue[4];
  uint8_t data = 0xff;
  if (cmd == 0xe0 || cmd == 0x0e)
    data &= ~1;
  if (cmd == 0xd0 || cmd == 0x0d)
    data &= ~2;
  if (cmd == 0xb0 || cmd == 0x0b)
    data &= ~4;
  if (cmd == 0x70 || cmd == 0x07)
    data &= ~8;
  return data;
}

uint8_t CModel2::IORead(unsigned offset)
{
  switch (offset)
  {
  case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:
    if (m_io.portConfig & (1 << offset))
    {
      switch (offset)
      {
      case 1:  {
        // port B: the Start input (active-low, bit 0x10 reads 1 when pressed).
        // Real Players is enforced via the ROM patch at 0x225C9C, not by
        // faking Start. Return the real input.
        return In0Read();
      }
      case 2:  return m_in[1];      // port C
      case 3:                       // port D (or the drive board)
        if (m_wheelBoardReplies)
          return m_wheelBoard->Read();
        return m_driveBoard.present ? DriveBoardRead() : m_rchase2Drive ? RailChase2DriveRead() : m_in[2];
      case 6:  return 0xFF;         // port G: DIP switches
      default: return 0xFF;
      }
    }
    return m_io.portValue[offset];
  case 0x0c:
    // serial channel 2: the light guns (MAME's lightgun_mux_r): a byte of a
    // position, or the off-screen bits
    if (m_lightgunMux < 8)
    {
      uint16_t v = m_gun[m_lightgunMux >> 1];
      return (m_lightgunMux & 1) ? uint8_t(v >> 8) : uint8_t(v);
    }
    return 0xfc | m_gunOffscreen;
  case 0x0d:
    return 0x0c;                    // RS-422 status (MAME's hack: receive full, transmit empty)
  case 0x0f:
  {
    uint8_t data = m_analog[m_io.analogChannel];
    m_io.analogChannel = (m_io.analogChannel + 1) & 7;
    return data;
  }
  default:
    return 0xFF;
  }
}

void CModel2::IOWrite(unsigned offset, uint8_t data)
{
  switch (offset)
  {
  case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:
    m_io.portValue[offset] = data;
    if (offset == 0)
      EEPROMWrite(data);            // port A
    else if (offset == 4 && m_driveBoard.present)
      DriveBoardWrite(data);        // port E: drive board command
    else if (offset == 4 && m_wheelBoard)
      m_wheelBoard->Write(data);    // port E: wheel drive board command
    else if (offset == 4 && m_billBoard)
      m_billBoard->Write(data);     // port E: billboard command
    // Port F: lamps (bits 2-7) and coin counters (MAME's lamp_output_w), as
    // Model 3's outputs
    if (m_outputs && offset == 4)
      m_outputs->SetValue(OutputRawDrive, data);
    else if (m_outputs && offset == 5)
    {
      m_outputs->SetValue(OutputLampStart, !!(data & 0x04));
      m_outputs->SetValue(OutputLampView1, !!(data & 0x08));
      m_outputs->SetValue(OutputLampView2, !!(data & 0x10));
      m_outputs->SetValue(OutputLampView3, !!(data & 0x20));
      m_outputs->SetValue(OutputLampView4, !!(data & 0x40));
      m_outputs->SetValue(OutputLampLeader, !!(data & 0x80));
      m_outputs->SetValue(OutputRawLamps, data);
    }
    break;
  case 0x08:
    m_io.portConfig = data;
    break;
  case 0x0a:
    m_lightgunMux = data;           // serial channel 2 (MAME's lightgun_mux_w)
    break;
  case 0x0f:
    m_io.analogChannel = data & 7;
    break;
  default:
    break;
  }
}


/******************************************************************************
 Drive board (Sega Ski Super G's ski board, Manx TT DX's motion slider)

 Commands on port E, replies on port D. Both games' power-on checks wait for
 CE (the board's power-on sequence, as Model 3's boards: CF, CE, ...), then
 send a game setting and wait for "ready":
   Ski Super G (i960 88B10): sends 00, waits CE; sends 511166, waits FF;
     0x1DF frames, else "DRIVE BOARD TROUBLE".
   Manx TT (i960 5F530): sends 3D, waits CE; sends 5BBA12, waits CD; 0x34E
     and 0x234 frames, else "Drive Board ... Not Respond" (Bx: error codes).
 The setting can be anything, so the board is paced by the commands it gets
 instead of by time: CF to the first 10, CE to the next 10, then it is ready.
 The ski board then works like Model 3's Ski Champ board (CSkiBoard): Dx
 selects what reads return (0 status, 1 DIP switches, 4 foot sensors, all on).
 The motion slider answers CD. No motion or vibration.
******************************************************************************/

uint8_t CModel2::DriveBoardRead()
{
  if (!m_driveBoard.initialized)
    return m_driveBoard.initCommands < 10 ? 0xcf : 0xce;
  if (!m_driveBoard.ski)
    return 0xcd;
  switch (m_driveBoard.readMode)
  {
  case 0:  return 0xff;             // status: no errors
  case 1:  return 0xcf;             // DIP switches (Ski Champ's)
  case 4:  return 0xff;             // foot sensors: left F0, right 0F
  default: return 0xff;
  }
}

void CModel2::DriveBoardWrite(uint8_t cmd)
{
  if (!m_driveBoard.initialized && ++m_driveBoard.initCommands >= 20)
    m_driveBoard.initialized = true;
  if (m_driveBoard.ski && (cmd >> 4) == 0x0d)
    m_driveBoard.readMode = cmd & 7;
}


/******************************************************************************
 Palette
******************************************************************************/

void CModel2::UpdatePaletteEntry(unsigned i)
{
  uint16_t c = m_paletteRAM[i];
  uint8_t r = (uint8_t) m_colorXlat[0x0080 / 2 + ((c >> 0) & 0x1f) * 0x100];
  uint8_t g = (uint8_t) m_colorXlat[0x4080 / 2 + ((c >> 5) & 0x1f) * 0x100];
  uint8_t b = (uint8_t) m_colorXlat[0x8080 / 2 + ((c >> 10) & 0x1f) * 0x100];
  r = m_gamma[r];
  g = m_gamma[g];
  b = m_gamma[b];
  m_palette[i] = 0xFF000000 | (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
}

void CModel2::PaletteWrite(unsigned offset, uint16_t data, uint16_t mask)
{
  m_paletteRAM[offset] = (m_paletteRAM[offset] & ~mask) | (data & mask);
  UpdatePaletteEntry(offset);
}


/******************************************************************************
 i960 address space (model2_base_mem, model2_tgp_mem, model2a_crx_mem)
******************************************************************************/

bool CModel2::Burst(UINT32 addr)
{
  // MAME's regions with the BURST flag
  if (addr < 0x00240000) return true;                                   // ROM, RAM
  if (addr >= 0x00500000 && addr < 0x00600000) return true;             // work RAM
  if (addr >= 0x00804000 && addr < 0x00888000) return !m_model2b && !m_model2c && addr < 0x00884000;   // geo_prg, function port (2A)
  if (addr >= 0x00900000 && addr < 0x00980000) return true;             // buffer RAM
  if (addr >= 0x01000000 && addr < 0x01200000) return (addr & 0x60000) == 0 || (addr & 0x60000) == 0x20000 || (addr & 0xF80000) >= 0x80000;
  if (addr >= 0x01800000 && addr < 0x0181c000) return true;             // palette, colour tables
  if (addr >= 0x01d00000 && addr < 0x01d04000) return true;             // backup RAM
  if (addr >= 0x01a00000 && addr < 0x01a20000) return (addr & 0xffff) < 0x4000;   // comm board memory
  if (addr >= 0x02000000 && addr < 0x04000000) return true;             // data ROM
  if (addr >= 0x06000000 && addr < 0x07000000) return true;
  if (addr >= 0x11600000 && addr < 0x11700000) return true;             // framebuffer
  if (addr >= 0x12000000 && addr < 0x12820000) return !m_model2b && !m_model2c;   // texture RAM, luma RAM
  if (addr >= 0x11000000 && addr < 0x11410000) return m_model2b || m_model2c;     // 2B/2C texture RAM, luma RAM
  return false;
}

static uint32_t g_wlogIP = 0;
static uint32_t g_wlogFrame = 0;
static FILE* g_wlog = nullptr;
static FILE* g_indyLab = nullptr;
static FILE* g_fixtureIO = nullptr;
static FILE* g_fixtureComm = nullptr;
static int g_fixtureSliceBudget = 0;
static int64_t g_fixtureSliceStart = 0;
static IndyLocalCollisionLab::History g_liveCollisionHistory;
// Lab input scheduler: separate from guest/network state, per process only.
static bool g_indyScriptRunning = false;
static uint64_t g_indyScriptStart = 0;
static unsigned g_indyScriptActor = 0;

uint32_t CModel2::ReadDword(uint32_t addr, uint32_t mask)
{
  if (addr < 0x00200000)
    return Get32(m_program, addr);
  if (m_extra != Extra::None)
  {
    uint32_t data;
    if (ExtraRead(addr, mask, &data))
      return data;
  }
  if (addr < 0x00240000)
  {
    // original Model 2: 128 KB of RAM, then the second 128 KB of the program ROM
    if (m_original && addr >= 0x00220000)
      return Get32(m_program, addr - 0x00200000);
    return Get32(m_ram, addr - 0x00200000);
  }
  if (addr >= 0x00500000 && addr < 0x00600000)
  {
    const uint32_t native=Get32(m_workRAM, addr - 0x00500000);
    // Select the ROM's native remove-AI path. For one participant, route the
    // branch to that path but leave the actual player-count RAM untouched; the
    // removal routine's later read still sees the real count.
    if (m_indyNoCpuEnabled && m_indyRoleConfigured && m_comm.IndyOnline() &&
        !m_comm.OnlineSessionFailed() && m_running==CPU_I960 && mask==0xffffffff) {
      const auto pc=m_i960.GetPIP();
      if (pc==0xac0cc && addr==0x544168 && native==1) return 2;
      if (pc==0xac0f4 && addr==0x53c394) return 1;
    }
    // Experimental local self-pose bypass: never modify guest RAM or the
    // remote pose/ring. Inactive/disconnected states invalidate local history.
    if (m_indyLocalCollisionEnabled) {
      const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
      const bool active=IndyLocalCollision::Active(true,m_comm.IndyOnline(),m_indyRoleConfigured,
        m_comm.OnlineSessionFailed(),IndyMotionRaceActive(),Get32(m_workRAM,INDY_RACE_COUNT),local);
      if (!active) { m_indyLocalCollision.Clear(); m_indyAiLocalCollision.Clear(); }
      else if (m_running==CPU_I960 && mask==0xffffffff) {
        const unsigned off=INDY_ACTOR_BASE-0x500000+local*INDY_ACTOR_STRIDE;
        const auto value=m_indyLocalCollision.Resolve(m_i960.GetPIP(),addr,local,m_frameNumber,
          {IndyFloat(Get32(m_workRAM,off+0x0c)),IndyFloat(Get32(m_workRAM,off+0x14))});
        if(value.substituted) {
          const uint32_t replacement=IndyFloatBits(value.value);
          if(g_indyLab) std::fprintf(g_indyLab,"K %llu %06x %u %08x %08x\n",
            (unsigned long long)m_frameNumber,m_i960.GetPIP(),local,native,replacement);
          return replacement;
        }
      }
    }
    // AI-vs-AI detector: only pairs simulated by this cabinet use local
    // physics. Cross-cabinet pairs and guest RAM stay native/untouched.
    if (m_indyAiLocalCollisionEnabled && m_running==CPU_I960 && mask==0xffffffff &&
        IndyLocalCollision::Active(true,m_comm.IndyOnline(),m_indyRoleConfigured,
          m_comm.OnlineSessionFailed(),IndyMotionRaceActive(),Get32(m_workRAM,INDY_RACE_COUNT),
          Get32(m_workRAM,INDY_LOCAL_ACTOR))) {
      const uint32_t pc=m_i960.GetPIP();
      const auto site=IndyAiLocalCollision::Decode(pc);
      if(site.valid) {
        const uint32_t a=m_i960.GetReg(16), b=m_i960.GetReg(17);
        const int ai=IndyActorIndex(a),bi=IndyActorIndex(b);
        if(ai>=2 && bi>=2) {
          auto actor=[&](uint32_t base,int index) {
            const unsigned o=base-0x500000;
            return IndyAiLocalCollision::Actor{base,unsigned(index),Get32(m_workRAM,o+0xa4),
              Get32(m_workRAM,o+4),Get32(m_workRAM,o+0x11c),
              {IndyFloat(Get32(m_workRAM,o+0x0c)),IndyFloat(Get32(m_workRAM,o+0x14))}};
          };
          const auto subject=actor(a,ai), candidate=actor(b,bi);
          const auto value=m_indyAiLocalCollision.Resolve(pc,addr,Get32(m_workRAM,INDY_LOCAL_ACTOR),
                                                         subject,candidate,m_frameNumber);
          if(value.substituted) return IndyFloatBits(value.value);
        }
      }
    }
    if (g_indyLab && std::getenv("SUPERMODEL_INDY_LAB_LIVE_HISTORY") &&
        (!m_comm.IndyOnline() || !m_indyRoleConfigured || !IndyMotionRaceActive() ||
         Get32(m_workRAM,INDY_RACE_COUNT)!=2 || Get32(m_workRAM,INDY_LOCAL_ACTOR)>=2))
      g_liveCollisionHistory.Clear();
    // LAB ONLY: use actual local physics history for local collision reads.
    // It is isolated from native actor storage, remote inputs and transport.
    if (g_indyLab && std::getenv("SUPERMODEL_INDY_LAB_LIVE_HISTORY") &&
        !std::getenv("SUPERMODEL_INDY_LAB_LOCAL_POSE") &&
        !std::getenv("SUPERMODEL_INDY_LAB_COLLISION_READS") && m_comm.IndyOnline() &&
        m_indyRoleConfigured && m_running==CPU_I960 && mask==0xffffffff &&
        IndyMotionRaceActive() && Get32(m_workRAM,INDY_RACE_COUNT)==2 &&
        Get32(m_program,0xac4e8)==0x90b43400 && Get32(m_program,0xac4fc)==0x90bc3400 &&
        Get32(m_program,0xac504)==0x90ac3400 && Get32(m_program,0xac510)==0x908c3400 &&
        Get32(m_program,0xac2ac)==0x90bd3400 && Get32(m_program,0xac2bc)==0x90b53400 &&
        Get32(m_program,0xac2c4)==0x908d3400 && Get32(m_program,0xac2cc)==0x90953400) {
      const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
      if (local<2) {
        const uint32_t base=0x53c7a0+local*0x1e4, pc=m_i960.GetPIP();
        const bool x=pc==0xac4e8 || pc==0xac504 || pc==0xac2ac || pc==0xac2c4;
        const bool z=pc==0xac4fc || pc==0xac510 || pc==0xac2bc || pc==0xac2cc;
        const bool history=pc==0xac504 || pc==0xac510 || pc==0xac2c4 || pc==0xac2cc;
        const unsigned field=history ? (x?0x144:0x148) : (x?0x124:0x12c);
        if ((x || z) && addr==base+field) {
          const unsigned off=base-0x500000;
          const IndyLocalCollisionLab::Vec now{IndyFloat(Get32(m_workRAM,off+0x0c)),
                                                IndyFloat(Get32(m_workRAM,off+0x14))};
          const auto pose=g_liveCollisionHistory.Step(m_frameNumber,local,now);
          if (pose.valid) {
            const auto p=history?pose.previous:pose.now;
            const uint32_t replacement=IndyFloatBits(x?p.x:p.z);
            std::fprintf(g_indyLab,"L %llu %06x %u %08x %08x %u\n",(unsigned long long)m_frameNumber,pc,local,native,replacement,pose.reset);
            return replacement;
          }
        }
      }
    }
    // LAB ONLY: change only local-player collision detector/response reads.
    // Shift the native history by the same amount, preserving its delta; this
    // is a hypothesis, not a validated treatment of resets/packet holes.
    if (g_indyLab && std::getenv("SUPERMODEL_INDY_LAB_COLLISION_READS") &&
        !std::getenv("SUPERMODEL_INDY_LAB_LOCAL_POSE") && !std::getenv("SUPERMODEL_INDY_LAB_LIVE_HISTORY") && m_comm.IndyOnline() &&
        m_indyRoleConfigured && m_running==CPU_I960 && mask==0xffffffff &&
        IndyMotionRaceActive() && Get32(m_workRAM,INDY_RACE_COUNT)==2 &&
        Get32(m_program,0xac4e8)==0x90b43400 && Get32(m_program,0xac4fc)==0x90bc3400 &&
        Get32(m_program,0xac504)==0x90ac3400 && Get32(m_program,0xac510)==0x908c3400 &&
        Get32(m_program,0xac2ac)==0x90bd3400 && Get32(m_program,0xac2bc)==0x90b53400 &&
        Get32(m_program,0xac2c4)==0x908d3400 && Get32(m_program,0xac2cc)==0x90953400) {
      const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
      if (local<2) {
        const uint32_t base=0x53c7a0+local*0x1e4, pc=m_i960.GetPIP();
        const bool x=pc==0xac4e8 || pc==0xac504 || pc==0xac2ac || pc==0xac2c4;
        const bool z=pc==0xac4fc || pc==0xac510 || pc==0xac2bc || pc==0xac2cc;
        const bool history=pc==0xac504 || pc==0xac510 || pc==0xac2c4 || pc==0xac2cc;
        const unsigned cached=x?0x124:0x12c, current=x?0x0c:0x14;
        if ((x || z) && addr==base+(history?(x?0x144:0x148):cached)) {
          const unsigned off=base-0x500000;
          const float now=IndyFloat(Get32(m_workRAM,off+current));
          const float raw=IndyFloat(native), last=IndyFloat(Get32(m_workRAM,off+cached));
          if (std::isfinite(now) && std::abs(now)<8192 && std::isfinite(raw) && std::isfinite(last)) {
            const float delta=last-raw;
            const float chosen=history ? now-(std::abs(delta)<8.0f?delta:0.0f) : now;
            const uint32_t replacement=IndyFloatBits(chosen);
            std::fprintf(g_indyLab,"Q %u %06x %u %08x %08x\n",g_wlogFrame,pc,local,native,replacement);
            return replacement;
          }
        }
      }
    }
    if (m_comm.Sgt24hOnline() && m_sgt24hRoleConfigured && m_running==CPU_I960 && mask==0xffffffff)
    {
      const uint32_t pc=m_i960.GetPIP();
      // Authority physics entry: 0x2ee00 first reads state +0x278.
      if(pc==0x2ee00 && addr==(m_i960.GetReg(16)+0x278) &&
         std::getenv("SUPERMODEL_SGT_SIM_TRACE"))
      {
        const uint32_t state=m_i960.GetReg(16);
        (void)state;
        if(std::getenv("SUPERMODEL_SGT_STATE_TRACE"))
        {
          auto word=[&](uint32_t a){return Get32(m_workRAM,a-0x500000);};
          auto backup=[&](uint32_t a){return Get32(m_backupRAM,a-0x01d00000);};
          if(++m_sgt24hPhysicsCalls%30==0)
            InfoLog("SGT_PHYSIC us=%llu frame=%llu calls=%llu state=%08x "
              "px=%08x py=%08x pz=%08x authority=%u seat=%u count=%u "
              "nativeFrames=%u rt=%08x t1=%08x t2=%08x t3=%08x t4=%08x "
              "t5=%08x t6=%08x t7=%08x t8=%08x",
              (unsigned long long)IndyAuditUs(),(unsigned long long)m_frameNumber,
              (unsigned long long)m_sgt24hPhysicsCalls,state,
              word(state+0x28),word(state+0x2c),word(state+0x30),
              word(0x510dd0),word(0x51095c),m_comm.NativeRelayCount(),
              word(0x510e8c),
              backup(0x1d00068),backup(0x1d00058),backup(0x1d0005c),
              backup(0x1d00060),backup(0x1d00064),backup(0x1d0006c),
              backup(0x1d0006e),backup(0x1d00070),backup(0x1d00072));
        }
        ++m_sgt24hSimTicks;
      }
      if (pc==0x21a550 || pc==0x21a554 || pc==0x21a558) return ObserveSgt24hDraw(addr,native);
    }
    if (addr == INDY_FLAG_TIMER && m_indyEntryWaiting && native == 0x41000000u &&
        m_running == CPU_I960 && mask == 0xffffffff && m_i960.GetPIP() == INDY_FLAG_TIMER_READ_PC)
    {
      // Only the flag overlay's last countdown step: its native callback
      // subtracts 8.0 and leaves flag phase 2 at zero. Keep one step left
      // until the verified pre-intro barrier releases. Other timer reads,
      // CPU work, vblanks and the native TCP ring all continue normally.
      if (!m_indyFlagExtended)
      {
        InfoLog("INDY 500 ENTRY: flag animation held for the synchronized release.");
        m_indyFlagExtended = true;
      }
      return 0x41800000u; // 16.0f -> 8.0f after the original decrement
    }
    if (m_indyMotionActive && m_running==CPU_I960 && mask==0xffffffff &&
        addr>=INDY_ACTOR_BASE && addr<INDY_ACTOR_BASE+INDY_ACTOR_STRIDE*IndyMotion::MaxActors)
    {
      const uint32_t pc=m_i960.GetPIP();
      if (pc==INDY_POSE_RX_PC || pc==INDY_DRAW_X_PC || pc==INDY_DRAW_Z_PC || pc==INDY_DRAW_YAW_PC)
        return IndyMotionRead(pc,addr,native);
    }
    if ((m_daytonaPrediction || m_daytonaTrace) && m_running==CPU_I960 &&
        addr>=DaytonaMotion::ActorBase && addr<DaytonaMotion::ActorBase+DaytonaMotion::ActorStride*DaytonaOnline::Cabinets)
      return DaytonaDrawRead(addr,mask,native);
    return native;
  }
  if (addr >= 0x00900000 && addr < 0x00980000)
    return m_bufferRAM[(addr & 0x1ffff) >> 2];
  if (addr >= 0x02000000 && addr < 0x04000000)
    return Get32(m_mainData, addr - 0x02000000);
  if (addr >= 0x06000000 && addr < 0x07000000)
    return Get32(m_mainData, addr - 0x06000000 + 0x1000000);

  if (addr >= 0x00800000 && addr < 0x00804000)
    return GeoRead((addr & 0x3fff) >> 2);
  if (addr >= 0x00804000 && addr < 0x00808000)
    return 0xffffffff;                                // geo_prg_r
  if (addr >= 0x00884000 && addr < 0x00888000) {
    const bool empty=m_fifoOut.values.empty();
    const uint32_t v=FIFOPop(m_fifoOut, CPU_I960, CPU_COPRO);
    if (g_fixtureIO && m_running==CPU_I960)
      std::fprintf(g_fixtureIO,"R %08x %08x %08x %08x %u\n",m_i960.GetPIP(),addr,mask,v,unsigned(empty));
    return v;
  }

  switch (addr)
  {
  case 0x00980000: return m_coproCtl;
  case 0x00980004: return m_fifoOut.values.empty() ? 1 : 0;   // fifo_control_r
  case 0x00980014:
    if (m_model2b || m_model2c)
      return m_coproCount == 0 ? 0xffffffff : 0;      // copro_status_r
    break;
  case 0x0098000c:
  {
    // the frame number latched at the last vblank (MAME's m_framenum): games pick
    // the display list buffer to build with it during the following frame
    uint8_t framenum = m_renderMode ? (m_vblankFrame & 1) << 2 : (m_vblankFrame & 2) << 1;
    return framenum | (m_videoControl & 3);
  }
  case 0x00e80000: return m_intReq;
  case 0x00e80004: return m_intEna;
  case 0x00f00000: case 0x00f00004: case 0x00f00008: case 0x00f0000c:
    return TimerRead((addr >> 2) & 3);
  default:
    break;
  }
  if (addr >= 0x00980030 && addr < 0x00980040)
  {
    // tgpid_r (Top Skater reads it and discards the result)
    static const uint8_t id[16] = { 0, 'T', 'A', 'H', 0, 'A', 'K', 'O', 0, 'Z', 'A', 'K', 0, 'M', 'T', 'K' };
    unsigned o = addr & 0xc;
    return id[o] | (uint32_t(id[o + 1]) << 8) | (uint32_t(id[o + 2]) << 16) | (uint32_t(id[o + 3]) << 24);
  }
  if (addr >= 0x00e00000 && addr < 0x00e00038)
    return Get32(m_waitStateRAM, addr - 0x00e00000);

  // Tilemaps (mirrored at +10000, +100000)
  if (addr >= 0x01000000 && addr < 0x01200000)
  {
    uint32_t a = addr & ~0x110000u;
    if (a < 0x01010000)
      return Read16x2(mask, [&](unsigned h) { return m_tiles.ReadTile(((a & 0xffff) >> 1) + h); });
    a = addr & ~0x100000u;
    if (a >= 0x01080000 && a < 0x01100000)
      return Read16x2(mask, [&](unsigned h) { return m_tiles.ReadChar(((a & 0x7ffff) >> 1) + h); });
    return 0;
  }
  if (addr >= 0x01800000 && addr < 0x01804000)
    return Read16x2(mask, [&](unsigned h) { return m_paletteRAM[((addr & 0x3fff) >> 1) + h]; });
  if (addr >= 0x01810000 && addr < 0x0181c000)
    return Read16x2(mask, [&](unsigned h) { return m_colorXlat[((addr - 0x01810000) >> 1) + h]; });

  // Original: the I/O board's dual port RAM (bytes 0 and 2 of each dword)
  if (m_original && addr >= 0x01c00000 && addr < 0x01c01000)
  {
    unsigned i = (addr & 0xfff) >> 1;
    uint32_t d = 0;
    if (mask & 0x000000ff)
      d |= m_dpram[i];
    if (mask & 0x00ff0000)
      d |= uint32_t(m_dpram[i + 1]) << 16;
    return d;
  }
  // 315-5649 I/O (8-bit registers in bytes 0 and 2 of each dword)
  if (addr >= 0x01c00000 && addr < 0x01c00020)
  {
    unsigned reg = (addr & 0x1f) >> 1;
    uint32_t d = 0;
    if (mask & 0x000000ff)
      d |= IORead(reg);
    if (mask & 0x00ff0000)
      d |= uint32_t(IORead(reg + 1)) << 16;
    return d;
  }
  // Model 2B's UART: its data and control registers in byte 0 of 2 words
  // (MAME's model2b_crx_mem, 0x009c0000-7 umask32 0x000000ff)
  if (m_model2b && (addr == 0x009c0000 || addr == 0x009c0004))
    return (mask & 0x000000ff) ? m_uart.Read((addr >> 2) & 1) : 0;
  // UART (bytes 0 and 2)
  if (addr == 0x01c80000)
  {
    uint32_t d = 0;
    if (mask & 0x000000ff)
      d |= m_uart.Read(0);
    if (mask & 0x00ff0000)
      d |= uint32_t(m_uart.Read(1)) << 16;
    return d;
  }
  if (addr >= 0x01d00000 && addr < 0x01d04000)
    return Get32(m_backupRAM, addr - 0x01d00000);

  // Communication board (MAME's m2comm, mirrored at +10000): its shared
  // memory, and the CN and FG flags
  if (addr >= 0x01a00000 && addr < 0x01a20000)
  {
    uint32_t a = addr & ~0x10000u;
    if (a < 0x01a04000)
    {
      unsigned o = a - 0x01a00000;
      const uint32_t native=m_comm.ReadShared(o) | (uint32_t(m_comm.ReadShared(o + 1)) << 8) |
        (uint32_t(m_comm.ReadShared(o + 2)) << 16) | (uint32_t(m_comm.ReadShared(o + 3)) << 24);
      if (g_fixtureComm)
        std::fprintf(g_fixtureComm,"%c %08x %08x %08x %08x\n",
          m_running==CPU_I960?'R':'X',m_running==CPU_I960?m_i960.GetPIP():0,addr,mask,native);
      // SGT observation only: preserve native read data and all wire semantics.
      // Online launch is program-CRC gated. g9/g11 hold copier source/destination.
      if (m_comm.Sgt24hOnline() && m_sgt24hRoleConfigured && m_running==CPU_I960 &&
          mask==0xffffffff && m_i960.GetPIP()==Sgt24h::RxCopyFinalLoadPC)
        m_comm.ObserveSgt24hRxCopy(m_i960.GetPIP(),m_i960.GetReg(2),
                                 m_i960.GetReg(25),m_i960.GetReg(27),addr,mask);
      if ((m_daytonaPrediction || m_daytonaTrace) && m_daytonaScene && mask==0xffffffff && m_running==CPU_I960 &&
          m_i960.GetPIP()==0x01aa74 && o>=DaytonaMotion::Rx && o<DaytonaMotion::Rx+7*DaytonaMotion::RowBytes)
        ObserveDaytonaCopy(o);
      // Decouple the local car from the relay round trip. This cabinet's own
      // car is read back out of the RX echo row, which is only current once
      // the frame has been out to the relay and back. Serve those reads from
      // the live local row instead. This runs before the draw hook, which
      // otherwise returns the raw echo for this seat. The ring image in
      // shared memory is never modified.
      if (m_srallycLocalDraw && m_srallycRaceLive && m_running==CPU_I960)
      {
        unsigned source=0;
        if (m_comm.SrallycLocalMirror(o,&source))
        {
          // Honour the caller's byte mask, exactly like the native read, so
          // 8- and 16-bit accesses see the mirrored lane as well.
          uint32_t live=0;
          for (unsigned i=0;i<4;++i)
            if (mask & (0xffu<<(i*8)))
              live |= uint32_t(m_comm.ReadShared(source+i))<<(i*8);
          ++m_srallycServed;
          return (native & ~mask) | (live & mask);
        }
        if (o>=m_comm.SrallycEchoOffset() && o<m_comm.SrallycEchoOffset()+SrallycMotion::RowBytes)
          ++m_srallycMissed;
      }
      if ((m_srallycPrediction || m_srallycTrace) && mask==0xffffffff && m_running==CPU_I960 &&
          o>=SrallycMotion::Rx && o<SrallycMotion::Rx+3*SrallycMotion::RowBytes)
        return SrallycDrawRead(o,native);
      return native;
    }
    if (a == 0x01a04000)
    {
      if (g_fixtureComm) std::fprintf(g_fixtureComm,"X %08x %08x %08x %08x\n",
        m_running==CPU_I960?m_i960.GetPIP():0,addr,mask,0u);
      uint32_t d = 0;
      if (mask & 0x000000ff)
        d |= m_comm.ReadCN();
      if (mask & 0x00ff0000)
      {
        uint8_t fg=m_comm.ReadFG();
        // Rev A race-only native busy wait, not a fabricated RX application.
        // Preserve the last native row and all real receive generations.
        const bool asyncPollOn = m_config["DaytonaAsyncPoll"].ValueAsDefault<bool>(true) &&
           m_comm.DaytonaOnline() && m_running==CPU_I960;
        // DaytonaScene() is deliberately NOT required here. Requiring the full
        // race-state m_workRAM snapshot creates a deadlock under real latency:
        // the network-gated FG bit throttles the guest so it never reaches the
        // RaceState scene, DaytonaScene() stays false, the override never
        // engages, and the FG bit stays network-gated. The PIP==0x1b24c check
        // plus the exact polling-loop program bytes already confirm the Rev A
        // race busy-wait, so decouple the FG bit to the native gate unconditionally
        // within that loop.
        if(asyncPollOn &&
           m_i960.GetPIP()==0x1b24c &&
           m_program.size()>0x1b25c &&
           Get32(m_program,0x1b240)==0x80183000 && Get32(m_program,0x1b244)==0x540054 &&
           Get32(m_program,0x1b24c)==0x80227400 && Get32(m_program,0x1b250)==0x4002 &&
           Get32(m_program,0x1b254)==0x58290303 && Get32(m_program,0x1b258)==0x30397ff0)
          fg=(fg&0x7f)|((m_workRAM[0x40054]^0x80)&0x80);
        d |= uint32_t(fg) << 16;
      }
      return d;
    }
    return 0;
  }

  if (addr >= 0x10000000 && addr < 0x10200000)
    return (uint32_t(m_renderUnk) << 14) | (uint32_t(m_renderMode) << 2) | uint32_t(m_renderTestMode);
  if (addr >= 0x10400000 && addr < 0x10600000)
    return m_video3d.PolygonCount();                  // polygon_count_r
  if (addr >= 0x11600000 && addr < 0x11700000)
  {
    std::vector<uint16_t> &fb = m_fbVRAM[(addr >> 19) & 1];
    return Read16x2(mask, [&](unsigned h) { return fb[((addr & 0x7ffff) >> 1) + h]; });
  }
  if ((m_model2b || m_model2c) && addr >= 0x11000000 && addr < 0x11400000)
    return m_textureRAM[(addr >> 21) & 1][(addr & (m_model2c ? 0x1fffff : 0xfffff)) >> 2];   // 2B: 1 MB each, mirrored; 2C: 2 MB
  if ((m_model2b || m_model2c) && addr >= 0x11400000 && addr < 0x11410000)
  {
    // luma RAM in bytes 0 and 2 of each dword
    unsigned i = (addr & 0xfffc) >> 1;
    return m_lumaRAM[i] | (uint32_t(m_lumaRAM[i + 1]) << 16);
  }
  if (!m_model2b && !m_model2c && addr >= 0x12000000 && addr < 0x12800000)
  {
    std::vector<uint32_t> &tex = m_textureRAM[(addr >> 22) & 1];
    return tex[(addr & 0x1fffff) >> 2];
  }
  if (!m_model2b && !m_model2c && addr >= 0x12800000 && addr < 0x12820000)
    return m_lumaRAM[(addr & 0x1ffff) >> 2];

  if (m_logIO)
    DebugLog("Model 2: unmapped read %08X (PC %08X)\n", addr, m_i960.GetPIP());
  return 0;
}

#include <cstdio>
#include <cstring>
void CModel2::WriteDword(uint32_t addr, uint32_t data, uint32_t mask)
{
  // LAB ONLY: substitute the current local physics coordinate for the local
  // ring echo at the two verified pose-copy stores. Never affect remote cars.
  if (g_indyLab && std::getenv("SUPERMODEL_INDY_LAB_LOCAL_POSE") &&
      !std::getenv("SUPERMODEL_INDY_LAB_COLLISION_READS") && !std::getenv("SUPERMODEL_INDY_LAB_LIVE_HISTORY") &&
      m_comm.IndyOnline() && m_indyRoleConfigured && m_running==CPU_I960 &&
      mask==0xffffffff && IndyMotionRaceActive() && Get32(m_workRAM,INDY_RACE_COUNT)==2 &&
      Get32(m_program,0xab37c)==0x92992124 && Get32(m_program,0xab3ac)==0x9299212c) {
    const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
    if (local<2) {
      const unsigned base=0x53c7a0+local*0x1e4;
      unsigned source=0;
      if (g_wlogIP==0xab37c && addr==base+0x124) source=0x0c;
      if (g_wlogIP==0xab3ac && addr==base+0x12c) source=0x14;
      if (source) {
        const unsigned replacement=Get32(m_workRAM,base-0x500000+source);
        std::fprintf(g_indyLab,"R %u %06x %u %08x %08x %08x\n",g_wlogFrame,g_wlogIP,local,data,replacement,m_i960.GetReg(20));
        data=replacement;
      }
    }
  }
  const bool indyModeWrite = addr == 0x0053c284 || addr == 0x0053c288;
  const bool indyTimerWrite = addr == 0x005ec6b0 || addr == 0x005ec6b4;
  if (g_wlog && ((addr >= 0x0053c7a0 && addr < 0x0053e000) || indyModeWrite || indyTimerWrite))
  {
    const uint32_t writePC = m_running==CPU_I960 ? m_i960.GetPIP() : g_wlogIP;
    std::fprintf(g_wlog, "W %u %06x %06x %08x %08x\n", g_wlogFrame, writePC, addr, data, mask);
    if (indyModeWrite) std::fflush(g_wlog);
  }
  if (g_indyLab && m_running==CPU_I960 && IndyMotionRaceActive() &&
      Get32(m_workRAM,INDY_RACE_COUNT)==2) {
    const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
    if (local<2 && addr >= 0x53c7a0+local*0x1e4 && addr < 0x53c7a0+(local+1)*0x1e4) {
      const unsigned a=0x3c7a0+local*0x1e4, b=0x3c7a0+(1-local)*0x1e4;
      const float dx=IndyFloat(Get32(m_workRAM,a+0x124))-IndyFloat(Get32(m_workRAM,b+0x124));
      const float dz=IndyFloat(Get32(m_workRAM,a+0x12c))-IndyFloat(Get32(m_workRAM,b+0x12c));
      if (dx*dx+dz*dz<100.0f)
        std::fprintf(g_indyLab,"C %u %06x %u %03x %08x %08x\n",g_wlogFrame,g_wlogIP,local,addr-(0x53c7a0+local*0x1e4),data,mask);
    }
  }
  if (g_indyLab && m_running==CPU_I960 && IndyMotionRaceActive() && mask==0xffffffff &&
      ((g_wlogIP==0x20ec4 && addr==0x53c59c) || (g_wlogIP==0x20ed0 && addr==0x53c5a4))) {
    std::fprintf(g_indyLab,"I %u %06x %08x %08x %08x %u\n",g_wlogFrame,g_wlogIP,addr,
      Get32(m_workRAM,addr-0x500000),data,Get32(m_workRAM,0x440b0));
    std::fflush(g_indyLab);
  }
  if (g_indyLab && m_running==CPU_I960 && g_wlogIP==0xac338 &&
      addr==0x5440b0 && mask==0xffffffff && data==1 && IndyMotionRaceActive()) {
    const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
    const uint32_t candidate=m_i960.GetReg(16);
    const bool actor=(candidate>=0x53c7a0 && candidate<0x53c7a0+32*0x1e4 &&
                      (candidate-0x53c7a0)%0x1e4==0);
    const unsigned other=actor ? (candidate-0x53c7a0)/0x1e4 : 999;
    if (local<8) {
      const unsigned ofs=0x3c7a0+local*0x1e4;
      const unsigned po=actor ? candidate-0x500000 : 0;
      const float lx=IndyFloat(Get32(m_workRAM,ofs+0x124));
      const float lz=IndyFloat(Get32(m_workRAM,ofs+0x12c));
      const float px=IndyFloat(Get32(m_workRAM,ofs+0x0c));
      const float pz=IndyFloat(Get32(m_workRAM,ofs+0x14));
      const float ox=actor?IndyFloat(Get32(m_workRAM,po+0x124)):0;
      const float oz=actor?IndyFloat(Get32(m_workRAM,po+0x12c)):0;
      std::fprintf(g_indyLab,"H %u %u %u %08x %.6f %.6f %.6f %.6f %.6f %.6f\n",
        g_wlogFrame,local,other,candidate,lx,lz,px,pz,ox,oz);
      std::fflush(g_indyLab);
    }
  }
  if (g_indyLab && g_wlogIP == 0xaa71c && mask == 0xffffffff && data == 30 &&
      addr >= 0x53c7a0 && addr < 0x53c7a0 + 13*0x1e4 && (addr-0x53c7a0)%0x1e4 == 0x104) {
    const unsigned actor=(addr-0x53c7a0)/0x1e4;
    const unsigned ofs=0x3c7a0+actor*0x1e4;
    const unsigned partner=Get32(m_workRAM,ofs+0xfc);
    const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
    const unsigned players=Get32(m_workRAM,INDY_RACE_COUNT);
    const float x=IndyFloat(Get32(m_workRAM,ofs+0x124));
    const float z=IndyFloat(Get32(m_workRAM,ofs+0x12c));
    const float px=partner<13?IndyFloat(Get32(m_workRAM,0x3c7a0+partner*0x1e4+0x124)):0;
    const float pz=partner<13?IndyFloat(Get32(m_workRAM,0x3c7a0+partner*0x1e4+0x12c)):0;
    std::fprintf(g_indyLab,"T %u %u %u %u %u %u %.6f %.6f %.6f %.6f\n",g_wlogFrame,actor,partner,local,players,IndyMotionRaceActive(),x,z,px,pz);
    std::fflush(g_indyLab);
  }
  if (addr < 0x00200000)
    return;                                           // ROM
  if (m_extra != Extra::None && ExtraWrite(addr, data, mask))
    return;
  if (addr < 0x00240000)
  {
    if (!(m_original && addr >= 0x00220000))
      Put32(m_ram, addr - 0x00200000, data, mask);
    return;
  }
  if (addr >= 0x00500000 && addr < 0x00600000)
  {
    Put32(m_workRAM, addr - 0x00500000, data, mask);
    // Last full-decoder store; observation only, after the native write.
    if (m_comm.Sgt24hOnline() && m_sgt24hRoleConfigured && m_running==CPU_I960 &&
        mask==0xffffffff && m_i960.GetPIP()==0x21624c)
      ObserveSgt24hDecode(addr);
    return;
  }
  if (addr >= 0x00900000 && addr < 0x00980000)
  {
    uint32_t &d = m_bufferRAM[(addr & 0x1ffff) >> 2];
    d = Combine32(d, data, mask);
    return;
  }

  if (addr >= 0x00800000 && addr < 0x00804000)
  {
    GeoWrite((addr & 0x3fff) >> 2, data);
    return;
  }
  if (addr >= 0x00804000 && addr < 0x00808000)
  {
    // geo_prg_w: the program upload (kept on 2B, not run: the geometrizer is
    // simulated) or data
    if (m_geoCtl & 0x80000000)
    {
      if (m_model2b && m_geoCount < 0x100000)
        m_geoProgram.push_back(data);
      if (m_geoLLE)
        m_geoSharc.ExternalDMAWrite(m_geoCount, data & 0xffff);   // host boot, as the copro
      m_geoCount++;
    }
    else
      GeoPush(data);
    return;
  }
  if (addr >= 0x00880000 && addr < 0x00884000)
  {
    if (g_fixtureIO && m_running==CPU_I960)
      std::fprintf(g_fixtureIO,"W %08x %08x %08x %08x 0\n",m_i960.GetPIP(),addr,mask,data);
    // copro_function_port_w
    uint32_t d = (data & 0x800fffff) | ((((addr & 0x3fff) >> 4) & 0xff) << 23);
    FIFOPush(m_fifoIn, d, CPU_I960, CPU_COPRO);
    return;
  }
  if (addr >= 0x00884000 && addr < 0x00888000)
  {
    if (g_fixtureIO && m_running==CPU_I960)
      std::fprintf(g_fixtureIO,"W %08x %08x %08x %08x 0\n",m_i960.GetPIP(),addr,mask,data);
    CoproFIFOWrite(data);
    return;
  }
  if (m_model2b && addr >= 0x008c0000 && addr < 0x008c1000)
  {
    m_sharc.ExternalIOPWrite((addr & 0xfff) >> 2, data);
    return;
  }
  if (m_model2b && addr >= 0x00840000 && addr < 0x00841000)
  {
    // the geometrizer SHARC's IOP registers (boot setup; nothing to do when simulated)
    if (m_geoLLE)
      m_geoSharc.ExternalIOPWrite((addr & 0xfff) >> 2, data);
    return;
  }

  switch (addr)
  {
  case 0x00980000:
    CoproCtlWrite(data, mask);
    return;
  case 0x00980008:
    // geo_ctl1_w
    if ((data ^ m_geoCtl) == 0x80000000)
    {
      if (data & 0x80000000)
      {
        m_geoCount = 0;
        m_geoProgram.clear();
        if (m_geoLLE)
        {
          m_geoSharc.Reset();
          m_geoSharc.SetHalt(true);
          m_geoSharc.SetFlagInput(0, false);
        }
      }
      else
      {
        DebugLog("Model 2: boot geo, %u dwords\n", m_geoCount);
        if (m_geoLLE)
        {
          m_geoSharc.SetHalt(false);
          // Debugging aid: "start,end" (hex) of the geometrizer's program disassembled to the log
          unsigned start = 0, end = 0;
          if (const char *range = getenv("SUPERMODEL_MODEL2_GEO_DISASM"))
            if (sscanf(range, "%x,%x", &start, &end) == 2)
              for (UINT32 pc = start; pc < end; pc++)
                InfoLog("GEO %05X: %012llX %s\n", pc, (unsigned long long) m_geoSharc.ReadProgramWord(pc), m_geoSharc.Disassemble(pc).c_str());
        }
        // Debugging aid: the uploaded geometrizer program to a file
        if (const char *file = getenv("SUPERMODEL_MODEL2_GEOPROGRAM"))
          if (FILE *fp = fopen(file, "wb"))
          {
            fwrite(m_geoProgram.data(), 4, m_geoProgram.size(), fp);
            fclose(fp);
          }
      }
    }
    m_geoCtl = data;
    return;
  case 0x0098000c:
    m_videoControl = Combine32(m_videoControl, data, mask);
    return;
  case 0x00980020:
    if (m_model2b)
      return;                                         // bank control (all games write 0)
    break;
  case 0x00e80000:
  {
    // irq_ack_w. The i960's lines are level sensitive: a line shared by
    // several requests (the timers share line 2) stays asserted when only
    // some of them are acknowledged, and the CPU takes it again once the
    // handler returns. The core reacts to edges (as MAME's): the line is
    // signalled again so it is held and taken. Over Rev acknowledges one of
    // two pending timers; the other was never taken, its timer never
    // restarted and the game's sound commands stopped.
    static const uint32_t lineMask[4] = { 0x001, 0x002, 0x3fc, 0xc00 };
    uint32_t before = m_intReq;
    m_intReq &= data;
    for (int line = 0; line < 4; line++)
    {
      if ((before & ~m_intReq & lineMask[line]) && (m_intReq & lineMask[line]))
        m_i960.SetIRQLine(line, false);
    }
    IRQUpdate();
    return;
  }
  case 0x00e80004:
    IRQEnableWrite(data, mask);
    return;
  case 0x00f00000: case 0x00f00004: case 0x00f00008: case 0x00f0000c:
    TimerWrite((addr >> 2) & 3, data, mask);
    return;
  case 0x0181c000:
    m_video3d.ZClipWrite(data);                       // model2_3d_zclip_w
    return;
  default:
    break;
  }
  if (addr >= 0x00e00000 && addr < 0x00e00038)
  {
    Put32(m_waitStateRAM, addr - 0x00e00000, data, mask);
    return;
  }

  if (addr >= 0x01000000 && addr < 0x01200000)
  {
    uint32_t a = addr & ~0x110000u;
    if (a < 0x01010000)
    {
      Write16x2(data, mask, [&](unsigned h, uint16_t d, uint16_t m) { m_tiles.WriteTile(((a & 0xffff) >> 1) + h, d, m); });
      return;
    }
    a = addr & ~0x100000u;
    if (a >= 0x01080000 && a < 0x01100000)
      Write16x2(data, mask, [&](unsigned h, uint16_t d, uint16_t m) { m_tiles.WriteChar(((a & 0x7ffff) >> 1) + h, d, m); });
    // The tilemap chip's sync registers also position the 3D (MAME's
    // xhout/xvout callbacks); 01020000 ABSEL and 01070000 sync switch ignored
    else if (a == 0x01040000 && (mask & 0xffff))
      m_video3d.HorizontalSync(uint16_t(data));
    else if (a == 0x01060000 && (mask & 0xffff))
      m_video3d.VerticalSync(uint16_t(data));
    return;
  }
  if (addr >= 0x01800000 && addr < 0x01804000)
  {
    Write16x2(data, mask, [&](unsigned h, uint16_t d, uint16_t m) { PaletteWrite(((addr & 0x3fff) >> 1) + h, d, m); });
    return;
  }
  if (addr >= 0x01810000 && addr < 0x0181c000)
  {
    Write16x2(data, mask, [&](unsigned h, uint16_t d, uint16_t m)
    {
      unsigned offset = ((addr - 0x01810000) >> 1) + h;
      m_colorXlat[offset] = (m_colorXlat[offset] & ~m) | (d & m);
      // writing the scroll colour table changes the palette
      if ((offset & 0xff) == 0x80 / 2)
        m_paletteDirty = true;
    });
    return;
  }
  if (m_original && addr >= 0x01c00000 && addr < 0x01c01000)
  {
    unsigned i = (addr & 0xfff) >> 1;
    if (mask & 0x000000ff)
      m_dpram[i] = uint8_t(data);
    if (mask & 0x00ff0000)
      m_dpram[i + 1] = uint8_t(data >> 16);
    // byte 11: the drive board command, which the I/O board passes on (its port E)
    if (m_wheelBoard && ((i == 0x11 && (mask & 0x000000ff)) || (i + 1 == 0x11 && (mask & 0x00ff0000))))
      m_wheelBoard->Write(m_dpram[0x11]);
    return;
  }
  if (addr >= 0x01c00000 && addr < 0x01c00020)
  {
    unsigned reg = (addr & 0x1f) >> 1;
    if (mask & 0x000000ff)
      IOWrite(reg, uint8_t(data));
    if (mask & 0x00ff0000)
      IOWrite(reg + 1, uint8_t(data >> 16));
    return;
  }
  if (m_model2b && (addr == 0x009c0000 || addr == 0x009c0004))
  {
    if (mask & 0x000000ff)
      m_uart.Write((addr >> 2) & 1, uint8_t(data));
    return;
  }
  if (addr == 0x01c80000)
  {
    if (mask & 0x000000ff)
      m_uart.Write(0, uint8_t(data));
    if (mask & 0x00ff0000)
      m_uart.Write(1, uint8_t(data >> 16));
    return;
  }
  if (addr >= 0x01d00000 && addr < 0x01d04000)
  {
    Put32(m_backupRAM, addr - 0x01d00000, data, mask);
    return;
  }
  if (addr >= 0x01a00000 && addr < 0x01a20000)
  {
    uint32_t a = addr & ~0x10000u;
    if (a < 0x01a04000)
    {
      unsigned o = a - 0x01a00000;
      if (g_fixtureComm)
        std::fprintf(g_fixtureComm,"%c %08x %08x %08x %08x\n",
          m_running==CPU_I960?'W':'X',m_running==CPU_I960?m_i960.GetPIP():0,addr,mask,data);
      for (unsigned b = 0; b < 4; b++)
        if (mask & (0xffu << (b * 8)))
          m_comm.WriteShared(o + b, uint8_t(data >> (b * 8)));
    }
    else if (a == 0x01a04000)
    {
      if (g_fixtureComm) std::fprintf(g_fixtureComm,"X %08x %08x %08x %08x\n",
        m_running==CPU_I960?m_i960.GetPIP():0,addr,mask,data);
      if (mask & 0x000000ff)
        m_comm.WriteCN(uint8_t(data));
      if (mask & 0x00ff0000)
        m_comm.WriteFG(uint8_t(data >> 16));
    }
    return;
  }

  if (addr >= 0x10000000 && addr < 0x10200000)
  {
    // render_mode_w: bit 0 test mode (host framebuffer access), bit 2 60 Hz, bit 14 unknown
    m_renderTestMode = (data & 1) != 0;
    m_renderMode = (data & 4) != 0;
    m_renderUnk = (data & 0x4000) != 0;
    return;
  }
  if (addr >= 0x11600000 && addr < 0x11700000)
  {
    std::vector<uint16_t> &fb = m_fbVRAM[(addr >> 19) & 1];
    Write16x2(data, mask, [&](unsigned h, uint16_t d, uint16_t m)
    {
      uint16_t &w = fb[((addr & 0x7ffff) >> 1) + h];
      w = (w & ~m) | (d & m);
    });
    return;
  }
  if ((m_model2b || m_model2c) && addr >= 0x11000000 && addr < 0x11400000)
  {
    uint32_t &d = m_textureRAM[(addr >> 21) & 1][(addr & (m_model2c ? 0x1fffff : 0xfffff)) >> 2];
    d = Combine32(d, data, mask);
    // Mark this sheet changed (bit 21 picks it: 0x11000000 = sheet 0,
    // 0x11200000 = sheet 1) so the renderer uploads it again
    m_textureDirty[(addr >> 21) & 1] = true;
    return;
  }
  if ((m_model2b || m_model2c) && addr >= 0x11400000 && addr < 0x11410000)
  {
    unsigned i = (addr & 0xfffc) >> 1;
    if (mask & 0x000000ff)
      m_lumaRAM[i] = uint8_t(data);
    if (mask & 0x00ff0000)
      m_lumaRAM[i + 1] = uint8_t(data >> 16);
    return;
  }
  if (!m_model2b && !m_model2c && addr >= 0x12000000 && addr < 0x12800000)
  {
    // tex0_w/tex1_w: each dword written carries 16 bits, into alternate halves
    std::vector<uint32_t> &tex = m_textureRAM[(addr >> 22) & 1];
    uint32_t offset = (addr & 0x1fffff) >> 2;
    uint32_t &d = tex[(offset >> 1) & 0x7ffff];
    if (offset & 1)
      d = (d & 0x0000ffff) | ((data & 0xffff) << 16);
    else
      d = (d & 0xffff0000) | (data & 0xffff);
    // Mark this sheet changed (bit 22 picks it: 0x12000000 = sheet 0,
    // 0x12400000 = sheet 1) so the renderer uploads it again
    m_textureDirty[(addr >> 22) & 1] = true;
    return;
  }
  if (!m_model2b && !m_model2c && addr >= 0x12800000 && addr < 0x12820000)
  {
    if (mask & 0xff)
      m_lumaRAM[(addr & 0x1ffff) >> 2] = uint8_t(data);
    return;
  }

  if (m_logIO)
    DebugLog("Model 2: unmapped write %08X = %08X & %08X (PC %08X)\n", addr, data, mask, m_i960.GetPIP());
}

// The board's wait states: the program writes Sega's area wait table (one word
// per memory area at 0xE00000: 01/02/04/08/10 = 0-4 waits, 20 = the device
// signals ready itself, bit 6 = DRAM) and each i960 data access to an area is
// stretched by its waits. Opcode fetches aren't charged (the i960KB's
// instruction cache), nor DRAM (page mode hits). The areas as sm2-emu's
// model2_area_timing.h, from Sega's table.
int CModel2::AreaWaits(uint32_t addr) const
{
  unsigned offset;
  if (addr < 0x00200000)                                offset = 0x00;   // program ROM
  else if (addr >= 0x00500000 && addr < 0x00600000)     offset = 0x08;   // work RAM
  else if (addr >= 0x00900000 && addr < 0x00980000)     offset = 0x04;   // buffer RAM
  else if (addr >= 0x01800000 && addr < 0x0181c000)     offset = 0x1c;   // palette, colour tables
  else if (addr >= 0x01a00000 && addr < 0x01a20000)     offset = 0x20;   // comm board
  else if (addr >= 0x01c00000 && addr < 0x01c80000)     offset = 0x24;   // I/O
  else if (addr >= 0x01c80000 && addr < 0x01d00000)     offset = 0x28;   // sound
  else if (addr >= 0x01d00000 && addr < 0x01d80000)     offset = 0x2c;   // backup RAM
  else if (addr >= 0x01d80000 && addr < 0x01e00000)     offset = 0x30;   // security
  else if ((addr >= 0x02000000 && addr < 0x04000000) || (addr >= 0x06000000 && addr < 0x07000000))
    offset = 0x34;                                                        // data ROM
  else
    return 0;
  uint8_t setting = m_waitStateRAM[offset];               // little endian: the word's low byte
  if (setting & 0x40)
    return 0;                                             // DRAM
  switch (setting & 0x3f)
  {
  case 0x02: return 1;
  case 0x04: return 2;
  case 0x08: return 3;
  case 0x10: return 4;
  default:   return 0;
  }
}

UINT8 CModel2::Read8(UINT32 addr)
{
  ChargeWaits(addr);
  unsigned shift = (addr & 3) * 8;
  return uint8_t(ReadDword(addr & ~3u, 0xffu << shift) >> shift);
}

UINT16 CModel2::Read16(UINT32 addr)
{
  ChargeWaits(addr);
  unsigned shift = (addr & 2) * 8;
  return uint16_t(ReadDword(addr & ~3u, 0xffffu << shift) >> shift);
}

UINT32 CModel2::Read32(UINT32 addr)
{
  ChargeWaits(addr);
  return ReadDword(addr & ~3u, 0xffffffff);
}

void CModel2::Write8(UINT32 addr, UINT8 data)
{
  ChargeWaits(addr);
  unsigned shift = (addr & 3) * 8;
  WriteDword(addr & ~3u, uint32_t(data) << shift, 0xffu << shift);
}

void CModel2::Write16(UINT32 addr, UINT16 data)
{
  ChargeWaits(addr);
  unsigned shift = (addr & 2) * 8;
  WriteDword(addr & ~3u, uint32_t(data) << shift, 0xffffu << shift);
}

void CModel2::Write32(UINT32 addr, UINT32 data)
{
  ChargeWaits(addr);
  WriteDword(addr & ~3u, data, 0xffffffff);
}


/******************************************************************************
 Inputs
******************************************************************************/

// Each game's controls, as MAME's input port sets (generated from MAME's
// model2.cpp by games_xml_model2_all.py: game -> its port set's layout)
static const struct { const char *game; const char *layout; } s_controlLayouts[] =
{
  { "daytona", "daytona" },
  { "daytonase", "daytona" },
  { "daytona93", "daytona" },
  { "daytonas", "daytona" },
  { "daytonat", "daytona" },
  { "daytonata", "daytona" },
  { "daytonam", "daytona" },
  { "daytonagtx", "daytona" },
  { "desert", "desert" },
  { "vcop", "gun" },
  { "vcopa", "gun" },
  { "vf2", "fighting" },
  { "vf2b", "fighting" },
  { "vf2a", "fighting" },
  { "vf2o", "fighting" },
  { "manxtt", "bike" },
  { "manxttc", "bike" },
  { "manxttdx", "bike" },
  { "srallyc", "srallyc" },
  { "srallycb", "srallyc" },
  { "srallycc", "srallyc" },
  { "srallycdx", "srallyc" },
  { "srallycdxa", "srallyc" },
  { "vcop2", "gun" },
  { "skytargt", "skytargt" },
  { "doaa", "fighting" },
  { "doaab", "fighting" },
  { "doaae", "fighting" },
  { "zeroguna", "fighting" },
  { "zerogunaj", "fighting" },
  { "motoraid", "bike" },
  { "motoraiddx", "bike" },
  { "airwlkrs", "fighting" },
  { "dynamcop", "fighting" },
  { "dyndeka2", "fighting" },
  { "pltkidsa", "fighting" },
  { "hpyagu98", "fighting" },
  { "rchase2", "analoggun" },
  { "rchase2a", "analoggun" },
  { "vstriker", "soccer" },
  { "vstrikero", "soccer" },
  { "fvipers", "fighting" },
  { "fvipersb", "fighting" },
  { "fvipersa", "fighting" },
  { "gunblade", "analoggun" },
  { "indy500", "indy500" },
  { "indy500d", "indy500" },
  { "indy500to", "indy500" },
  { "von", "von" },
  { "vonu", "von" },
  { "vonj", "von" },
  { "vonr", "von" },
  { "schamp", "fighting" },
  { "sfight", "fighting" },
  { "lastbrnx", "fighting" },
  { "lastbrnxu", "fighting" },
  { "lastbrnxj", "fighting" },
  { "doa", "fighting" },
  { "doab", "fighting" },
  { "sgt24h", "indy500" },
  { "powsled", "powsled" },
  { "powsledr", "powsled" },
  { "powsledm", "powsled" },
  { "dynabb", "fighting" },
  { "dynabb97", "fighting" },
  { "overrevb", "indy500" },
  { "overrevba", "indy500" },
  { "zerogun", "fighting" },
  { "zerogunj", "fighting" },
  { "dynamcopb", "fighting" },
  { "dyndeka2b", "fighting" },
  { "pltkids", "fighting" },
  { "skisuprg", "ski" },
  { "stcc", "indy500" },
  { "stccb", "indy500" },
  { "stcca", "indy500" },
  { "stcco", "indy500" },
  { "waverunr", "waverunr" },
  { "bel", "analoggun" },
  { "hotd", "gun" },
  { "hotdo", "gun" },
  { "hotdp", "gun" },
  { "overrev", "indy500" },
  { "rascot2", "fighting" },
  { "segawski", "segawski" },
  { "topskatr", "topskatr" },
  { "topskatru", "topskatr" },
  { "topskatruo", "topskatr" },
  { "topskatrj", "topskatr" },
  { "dynamcopc", "fighting" },
};

CModel2::Layout CModel2::LayoutOf(const std::string &game, const std::string &parent)
{
  static const std::map<std::string, Layout> names =
  {
    { "daytona", Layout::Daytona }, { "desert", Layout::Desert }, { "gun", Layout::Gun }, { "fighting", Layout::Fighting },
    { "soccer", Layout::Soccer }, { "bike", Layout::Bike }, { "srallyc", Layout::SegaRally }, { "indy500", Layout::Indy500 },
    { "skytargt", Layout::SkyTarget }, { "analoggun", Layout::AnalogGun }, { "von", Layout::VirtualOn }, { "powsled", Layout::PowerSled },
    { "ski", Layout::Ski }, { "waverunr", Layout::WaveRunner }, { "segawski", Layout::WaterSki }, { "topskatr", Layout::TopSkater },
  };
  for (const std::string &name : { game, parent })
    for (const auto &e : s_controlLayouts)
      if (name == e.game)
      {
        auto it = names.find(e.layout);
        if (it != names.end())
          return it->second;
      }
  return Layout::Fighting;   // MAME's model2/model2crx: two joysticks with 4 buttons each
}

void CModel2::UpdateInputs(void)
{
  if (!m_inputs)
    return;

  auto sw = [](const std::shared_ptr<CSwitchInput> &in) -> bool { return in && in->value; };
  auto axis = [](const std::shared_ptr<CAxisInput> &in, uint8_t center = 0x80) -> uint8_t { return in ? (uint8_t) in->value : center; };
  // a value 0-255 scaled to [lo, hi] (reversed: hi to lo)
  auto range = [](uint8_t v, int lo, int hi, bool reverse = false) -> uint8_t
  {
    int r = lo + (int(v) * (hi - lo) + 127) / 255;
    return (uint8_t) (reverse ? hi + lo - r : r);
  };
  uint8_t in0 = 0, in1 = 0, in2 = 0;
  const uint32_t inputs = m_game.inputs;
  const std::string &name = m_game.name;
  const std::string &parent = m_game.parent;
  auto is = [&](const char *n) { return name == n || parent == n; };

  // MAME's model2 port set: coins, test, service, start 1 and 2
  in0 |= sw(m_inputs->coin[0]) ? 0x01 : 0;
  in0 |= sw(m_inputs->coin[1]) ? 0x02 : 0;
  in0 |= sw(m_inputs->test[0]) ? 0x04 : 0;
  in0 |= sw(m_inputs->service[0]) ? 0x08 : 0;
  in0 |= sw(m_inputs->start[0]) ? 0x10 : 0;

  // a joystick and buttons per player in IN1 (P1) and IN2 (P2): buttons
  // 1-4 in bits 0-3, down, up, right, left in bits 4-7
  auto joystick = [&](int p, uint8_t &v)
  {
    v |= sw(m_inputs->down[p]) ? 0x10 : 0;
    v |= sw(m_inputs->up[p]) ? 0x20 : 0;
    v |= sw(m_inputs->right[p]) ? 0x40 : 0;
    v |= sw(m_inputs->left[p]) ? 0x80 : 0;
  };

  uint8_t steer = m_inputs->steering ? (uint8_t) m_inputs->steering->value : 0x80;
  uint8_t accel = m_inputs->accelerator ? (uint8_t) m_inputs->accelerator->value : 0;
  uint8_t brake = m_inputs->brake ? (uint8_t) m_inputs->brake->value : 0;

  // Frame-scheduled analogue input for a lab trace only. It does not write
  // game RAM and cannot make two networked emulators deterministic.
  const char *script = std::getenv("SUPERMODEL_INDY_LAB_INPUT_SCRIPT");
  if (g_indyLab && script && m_comm.IndyOnline() && m_indyRoleConfigured &&
      Get32(m_workRAM,INDY_MODE)==5 && Get32(m_workRAM,INDY_SUBMODE)==7 &&
      Get32(m_workRAM,INDY_PLAYING)==1 &&
      (Get32(m_workRAM,INDY_CAR_PHASE)==4 ||
       (g_indyScriptRunning && Get32(m_workRAM,INDY_CAR_PHASE)==5)) &&
      Get32(m_workRAM,INDY_RACE_COUNT)==2 && Get32(m_workRAM,INDY_LOCAL_ACTOR)<2) {
    static const std::string text(script);
    static std::vector<IndyFrameInputs::Segment> segments;
    static const bool parsed=IndyFrameInputs::Parse(text,segments);
    if (parsed) {
      const unsigned actor=Get32(m_workRAM,INDY_LOCAL_ACTOR);
      if (!g_indyScriptRunning || g_indyScriptActor!=actor || m_frameNumber<g_indyScriptStart) {
        g_indyScriptRunning=true; g_indyScriptStart=m_frameNumber; g_indyScriptActor=actor;
      }
      const uint64_t rf=m_frameNumber-g_indyScriptStart;
      const auto command=IndyFrameInputs::At(segments,actor,rf);
      steer=(uint8_t)command.steer; accel=(uint8_t)command.accel; brake=(uint8_t)command.brake;
      const unsigned own=0x3c7a0+actor*0x1e4, peer=0x3c7a0+(1-actor)*0x1e4;
      std::fprintf(g_indyLab,"B %llu %llu %llu %u %u %u %u %.6f %.6f %.6f %.6f\n",
        (unsigned long long)m_frameNumber,(unsigned long long)IndyAuditUs(),(unsigned long long)rf,
        actor,unsigned(steer),unsigned(accel),unsigned(brake),
        IndyFloat(Get32(m_workRAM,own+0x0c)),IndyFloat(Get32(m_workRAM,own+0x14)),
        IndyFloat(Get32(m_workRAM,peer+0x124)),IndyFloat(Get32(m_workRAM,peer+0x12c)));
    } else {
      static bool logged=false;
      if (!logged) { std::fprintf(g_indyLab,"BAD_INPUT_SCRIPT\n"); std::fflush(g_indyLab); logged=true; }
    }
  } else g_indyScriptRunning=false;

  switch (m_layout)
  {
  case Layout::Fighting:
  default:
  {
    // Virtua Fighter 2, Fighting Vipers, Last Bronx (punch, kick, guard),
    // Dead or Alive (hold, punch, kick), Sonic Championship (punch, kick,
    // barrier), Dynamite Cop (punch, kick, jump), Zero Gunner, Pilot Kids,
    // Air Walkers, Dynamite Baseball...: MAME's model2crx port set
    in0 |= sw(m_inputs->start[1]) ? 0x20 : 0;
    uint8_t *port[2] = { &in1, &in2 };
    for (int p = 0; p < 2; p++)
    {
      uint8_t &v = *port[p];
      v |= sw(m_inputs->punch[p]) ? 0x01 : 0;
      v |= sw(m_inputs->kick[p]) ? 0x02 : 0;
      v |= sw(m_inputs->guard[p]) ? 0x04 : 0;
      v |= sw(m_inputs->escape[p]) ? 0x08 : 0;
      joystick(p, v);
    }
    // Dynamite Baseball: the bat swing is analog (channels 0 and 1); a
    // button swings fully
    if (is("dynabb") || is("dynabb97"))
    {
      m_analog[0] = sw(m_inputs->guard[0]) ? 0xFF : 0x00;
      m_analog[1] = sw(m_inputs->guard[1]) ? 0xFF : 0x00;
    }
    break;
  }

  case Layout::Soccer:
    // Virtua Striker: long pass, shoot, short pass in bits 0-2
    in0 |= sw(m_inputs->start[1]) ? 0x20 : 0;
    for (int p = 0; p < 2; p++)
    {
      uint8_t &v = p ? in2 : in1;
      v |= sw(m_inputs->longPass[p]) ? 0x01 : 0;
      v |= sw(m_inputs->shoot[p]) ? 0x02 : 0;
      v |= sw(m_inputs->shortPass[p]) ? 0x04 : 0;
      joystick(p, v);
    }
    break;

  case Layout::VirtualOn:
    // Cyber Troopers Virtual-On: the left stick and its shot/dash buttons in
    // IN1, the right ones in IN2
    in1 |= sw(m_inputs->twinJoyShot1) ? 0x01 : 0;
    in1 |= sw(m_inputs->twinJoyTurbo1) ? 0x02 : 0;
    in1 |= sw(m_inputs->twinJoyDown1) ? 0x10 : 0;
    in1 |= sw(m_inputs->twinJoyUp1) ? 0x20 : 0;
    in1 |= sw(m_inputs->twinJoyRight1) ? 0x40 : 0;
    in1 |= sw(m_inputs->twinJoyLeft1) ? 0x80 : 0;
    in2 |= sw(m_inputs->twinJoyShot2) ? 0x01 : 0;
    in2 |= sw(m_inputs->twinJoyTurbo2) ? 0x02 : 0;
    in2 |= sw(m_inputs->twinJoyDown2) ? 0x10 : 0;
    in2 |= sw(m_inputs->twinJoyUp2) ? 0x20 : 0;
    in2 |= sw(m_inputs->twinJoyRight2) ? 0x40 : 0;
    in2 |= sw(m_inputs->twinJoyLeft2) ? 0x80 : 0;
    break;

  case Layout::Daytona:
    // Daytona USA (I/O board): wheel and pedals 20-E0 (MAME's ports); the
    // unconnected channels read FF. VR buttons (red, blue, yellow, green)
    for (int i = 3; i < 8; i++)
      m_analog[i] = 0xFF;
    m_analog[0] = (uint8_t) (0x20 + steer * 0xC0 / 255);
    m_analog[1] = (uint8_t) (0x20 + accel * 0xC0 / 255);
    m_analog[2] = (uint8_t) (0x20 + brake * 0xC0 / 255);
    in0 |= sw(m_inputs->vr[0]) ? 0x20 : 0;
    in0 |= sw(m_inputs->vr[1]) ? 0x40 : 0;
    in0 |= sw(m_inputs->vr[2]) ? 0x80 : 0;
    in1 |= sw(m_inputs->vr[3]) ? 0x01 : 0;
    break;

  case Layout::Desert:
  {
    // Desert Tank (I/O board): steering, accelerator, brake on channels 0-2;
    // VR 1-3 in IN0 bits 5-7; shift (toggle) IN1 bit 0, machine gun bit 4,
    // cannon bit 5
    for (int i = 3; i < 8; i++)
      m_analog[i] = 0xFF;
    m_analog[0] = steer;
    m_analog[1] = accel;
    m_analog[2] = brake;
    in0 |= sw(m_inputs->vr[0]) ? 0x20 : 0;
    in0 |= sw(m_inputs->vr[1]) ? 0x40 : 0;
    in0 |= sw(m_inputs->vr[2]) ? 0x80 : 0;
    if (m_inputs->gearShiftUp && m_inputs->gearShiftUp->Pressed())
      m_gearSel ^= 1;
    in1 |= (m_gearSel & 1) ? 0x01 : 0;
    in1 |= sw(m_inputs->analogJoyTrigger1) ? 0x10 : 0;
    in1 |= sw(m_inputs->analogJoyTrigger2) ? 0x20 : 0;
    break;
  }

  case Layout::SegaRally:
    // Sega Rally: wheel, accelerator, brake on analog channels 0-2; start is
    // bit 6 and the VR button bit 5
    m_analog[0] = steer;
    m_analog[1] = accel;
    m_analog[2] = brake;
    if (in0 & 0x10)
      in0 = (in0 & ~0x10) | 0x40;
    in0 |= sw(m_inputs->vr[0]) ? 0x20 : 0;
    break;

  case Layout::Bike:
    // The bikes (Manx TT, Motor Raid; MAME's manxtt ports): throttle, brake,
    // bank (lean, the wheel, reversed) on analog channels 0-2; start is bit
    // 6, shift up/down IN1 bits 4/5 (Motor Raid: punch, kick)
    m_analog[0] = accel;
    m_analog[1] = brake;
    m_analog[2] = (uint8_t) (0xFF - steer);
    if (in0 & 0x10)
      in0 = (in0 & ~0x10) | 0x40;
    if (is("motoraid"))
    {
      in1 |= sw(m_inputs->punch[0]) ? 0x10 : 0;
      in1 |= sw(m_inputs->kick[0]) ? 0x20 : 0;
    }
    else
    {
      in1 |= sw(m_inputs->gearShiftUp) ? 0x10 : 0;
      in1 |= sw(m_inputs->gearShiftDown) ? 0x20 : 0;
    }
    break;

  case Layout::Indy500:
  {
    // Indy 500, Super GT 24h, Over Rev: wheel, gas, brake on channels 0-2
    // (Super GT and Over Rev: the pedals reversed); start is bit 6; view 1/2
    // IN1 bits 0/1, shift up/down bits 4/5
    const bool reversed = is("sgt24h") || is("overrev");
    m_analog[0] = steer;
    m_analog[1] = reversed ? (uint8_t) (0xFF - accel) : accel;
    m_analog[2] = reversed ? (uint8_t) (0xFF - brake) : brake;
    if (in0 & 0x10)
      in0 = (in0 & ~0x10) | 0x40;
    in1 |= sw(m_inputs->vr[0]) ? 0x01 : 0;
    in1 |= sw(m_inputs->vr[1]) ? 0x02 : 0;
    in1 |= sw(m_inputs->gearShiftUp) ? 0x10 : 0;
    in1 |= sw(m_inputs->gearShiftDown) ? 0x20 : 0;
    break;
  }

  case Layout::SkyTarget:
    // Sky Target: the stick's Y on channel 0, X (reversed) on 2; start is
    // bit 6, view IN0 bit 5; machine gun, missile IN1 bits 4/5
    m_analog[0] = axis(m_inputs->analogJoyY);
    m_analog[2] = (uint8_t) (0xFF - axis(m_inputs->analogJoyX));
    if (in0 & 0x10)
      in0 = (in0 & ~0x10) | 0x40;
    in0 |= sw(m_inputs->viewChange) ? 0x20 : 0;
    in1 |= sw(m_inputs->analogJoyTrigger1) ? 0x10 : 0;
    in1 |= sw(m_inputs->analogJoyTrigger2) ? 0x20 : 0;
    break;

  case Layout::AnalogGun:
  {
    // Rail Chase 2, Gunblade NY, Behind Enemy Lines: a gun on a stick per
    // player, its position on the analog channels (MAME's ranges); triggers
    // IN1 bits 0/1, missiles (Behind Enemy Lines) bits 4/5
    in0 |= sw(m_inputs->start[1]) ? 0x20 : 0;
    uint8_t x[2], y[2];
    for (int p = 0; p < 2; p++)
    {
      x[p] = axis(m_inputs->analogGunX[p]);
      y[p] = axis(m_inputs->analogGunY[p]);
      in1 |= sw(m_inputs->analogTriggerLeft[p]) ? (1 << p) : 0;
      in1 |= sw(m_inputs->analogTriggerRight[p]) ? (0x10 << p) : 0;
    }
    if (is("rchase2a"))
    {
      m_analog[0] = x[1]; m_analog[1] = x[0]; m_analog[2] = y[1]; m_analog[3] = y[0];
    }
    else if (is("rchase2"))
    {
      m_analog[0] = range(x[1], 0x34, 0xC7, true);
      m_analog[1] = range(x[0], 0x3A, 0xCA, true);
      m_analog[2] = range(y[1], 0x1C, 0xCB, true);
      m_analog[3] = range(y[0], 0x1C, 0xCB, true);
    }
    else
    {
      m_analog[0] = range(x[0], 0x69, 0xFF);
      m_analog[1] = range(x[1], 0x00, 0x96);
      m_analog[2] = range(y[0], 0x11, 0xAE);
      m_analog[3] = range(y[1], 0x11, 0xAE);
    }
    break;
  }

  case Layout::PowerSled:
    // Power Sled: the right and left pedals of each sled on channels 1/3
    // (P1) and 5/7 (P2); entry and call IN1 bits 0/1 (P1), 2/3 (P2)
    m_analog[1] = accel;
    m_analog[3] = brake;
    in1 |= sw(m_inputs->punch[0]) ? 0x01 : 0;
    in1 |= sw(m_inputs->kick[0]) ? 0x02 : 0;
    in1 |= sw(m_inputs->punch[1]) ? 0x04 : 0;
    in1 |= sw(m_inputs->kick[1]) ? 0x08 : 0;
    in0 |= sw(m_inputs->escape[0]) ? 0x80 : 0;   // cancel error
    break;

  case Layout::Ski:
    // Ski controls (Sega Ski Super G, MAME's skisuprg ports): swing on analog
    // channel 0, inclining on 1 (as Model 3's Ski Champ: Y then X); select
    // 1/2/3 in IN0 bits 6/7/4 (no start button: bit 4 is select 3), zoom in
    // (pole right) IN0 bit 5, zoom out (pole left) IN1 bit 0. The foot sensors
    // come from the drive board (DriveBoardRead).
    m_analog[0] = m_inputs->skiY ? (uint8_t) m_inputs->skiY->value : 0x80;
    m_analog[1] = m_inputs->skiX ? (uint8_t) m_inputs->skiX->value : 0x80;
    in0 &= ~0x10;
    in0 |= sw(m_inputs->skiSelect1) ? 0x40 : 0;
    in0 |= sw(m_inputs->skiSelect2) ? 0x80 : 0;
    in0 |= sw(m_inputs->skiSelect3) ? 0x10 : 0;
    in0 |= sw(m_inputs->skiPollRight) ? 0x20 : 0;
    in1 |= sw(m_inputs->skiPollLeft) ? 0x01 : 0;
    break;

  case Layout::WaveRunner:
    // Wave Runner (MAME's waverunr ports): handle bar (the wheel), roll
    // (joystick X), throttle (accelerator) and pitch (joystick Y) on analog
    // channels 0-3, throttle and pitch reversed; start is bit 6, view IN1
    // bit 0. IN2 bit 3 (MAME: active high, a safety sensor) reads 0.
    m_analog[0] = steer;
    m_analog[1] = axis(m_inputs->analogJoyX);
    m_analog[2] = (uint8_t) (0xFF - accel);
    m_analog[3] = (uint8_t) (0xFF - axis(m_inputs->analogJoyY));
    if (in0 & 0x10)
      in0 = (in0 & ~0x10) | 0x40;
    in1 |= sw(m_inputs->viewChange) ? 0x01 : 0;
    in2 |= 0x08;
    break;

  case Layout::WaterSki:
    // Sega Water Ski: slide on channel 0 (joystick X); no start button: set
    // IN1 bit 0 (guard), select up IN1 bit 1, select down IN0 bit 6, pitch
    // left/right IN1 bits 2/3 (punch, kick)
    m_analog[0] = axis(m_inputs->analogJoyX);
    in0 &= ~0x10;
    in0 |= sw(m_inputs->down[0]) ? 0x40 : 0;
    in1 |= sw(m_inputs->guard[0]) || sw(m_inputs->start[0]) ? 0x01 : 0;
    in1 |= sw(m_inputs->up[0]) ? 0x02 : 0;
    in1 |= sw(m_inputs->punch[0]) ? 0x04 : 0;
    in1 |= sw(m_inputs->kick[0]) ? 0x08 : 0;
    break;

  case Layout::TopSkater:
    // Top Skater: curving (joystick X) and slide (joystick Y) on channels
    // 0/1; select right/left IN0 bits 4/7, jump front IN0 bit 5 (punch), start
    // bit 6, jump tail IN1 bit 0 (kick)
    m_analog[0] = axis(m_inputs->analogJoyX);
    m_analog[1] = axis(m_inputs->analogJoyY);
    in0 &= ~0x10;
    in0 |= sw(m_inputs->start[0]) ? 0x40 : 0;
    in0 |= sw(m_inputs->right[0]) ? 0x10 : 0;
    in0 |= sw(m_inputs->left[0]) ? 0x80 : 0;
    in0 |= sw(m_inputs->punch[0]) ? 0x20 : 0;
    in1 |= sw(m_inputs->kick[0]) ? 0x01 : 0;
    break;

  case Layout::Gun:
  {
    // Light guns (The House of the Dead, Virtua Cop, Virtua Cop 2): triggers
    // in IN1 bits 0-1, the second start button in IN0 bit 5; Supermodel's gun
    // range ([150,651] x [80,465]) scaled to MAME's port ranges. Shooting off
    // screen (the inputs' off-screen trigger) reloads. Virtua Cop's I/O board
    // passes them on in its DPRAM (UpdateIOBoard).
    const bool vcop2 = is("vcop2");
    const bool vcop = is("vcop");
    for (int g = 0; g < 2; g++)
    {
      if (!(inputs & (g == 0 ? Game::INPUT_GUN1 : Game::INPUT_GUN2)) || !m_inputs->gunX[g] || !m_inputs->gunY[g] || !m_inputs->trigger[g])
        continue;
      const int xMin = vcop2 ? (g == 0 ? 137 : 134) : vcop ? (g == 0 ? 131 : 128) : (g == 0 ? 173 : 163);
      const int xMax = vcop2 ? (g == 0 ? 630 : 627) : vcop ? (g == 0 ? 630 : 627) : 596;
      const int yMin = vcop2 ? 36 : vcop ? (g == 0 ? 36 : 39) : 87, yMax = vcop2 || vcop ? 425 : 380;
      int x = std::clamp(int(m_inputs->gunX[g]->value), 150, 651);
      int y = std::clamp(int(m_inputs->gunY[g]->value), 80, 465);
      m_gun[g * 2 + 1] = (uint16_t) (xMin + (x - 150) * (xMax - xMin) / (651 - 150));
      m_gun[g * 2 + 0] = (uint16_t) (yMin + (y - 80) * (yMax - yMin) / (465 - 80));
      // the off-screen input alone reloads: it also pulls the trigger
      in1 |= (m_inputs->trigger[g]->value || m_inputs->trigger[g]->offscreenValue) ? (1 << g) : 0;
      // off screen: the off-screen input, or (as MAME does) the gun within 5% of
      // an edge of its range, e.g. a mouse moved out of the window
      const int borderX = (651 - 150) / 20, borderY = (465 - 80) / 20;
      bool offscreen = m_inputs->trigger[g]->offscreenValue != 0 ||
        x <= 150 + borderX || x >= 651 - borderX || y <= 80 + borderY || y >= 465 - borderY;
      m_gunOffscreen = (uint8_t) ((m_gunOffscreen & ~(1 << g)) | ((offscreen ? 1 : 0) << g));
      if (g == 1)
        in0 |= sw(m_inputs->start[1]) ? 0x20 : 0;
    }
    break;
  }
  }

  // 4-speed shifter (Daytona, Sega Rally; MAME's daytona_gearbox_r): the gear
  // stays selected, IN1 bits 4-6 active high
  if ((inputs & Game::INPUT_SHIFT4) && m_inputs->gearShift4)
  {
    static const uint8_t gearValue[5] = { 0, 2, 1, 6, 5 };
    int gear = m_inputs->gearShift4->value;
    if (gear >= 0 && gear <= 4)
      m_gearSel = (uint8_t) gear;
    in1 |= gearValue[m_gearSel] << 4;
  }

  if (m_original)
  {
    UpdateIOBoard(m_analog, in0, in1, in2);
    return;
  }

  m_in[0] = ~in0;
  m_in[1] = (inputs & Game::INPUT_SHIFT4) ? (uint8_t) ((~in1 & 0x8f) | (in1 & 0x70)) : (uint8_t) ~in1;   // gear bits are active high
  m_in[2] = ~in2;
}

/******************************************************************************
 Protection and per-game extras (MAME's model2.cpp)

 - 315-5881 (Dynamite Cop, Zero Gunner, Pilot Kids; key in Games.xml):
   MAME's model2_5881_mem. 64 KB of RAM at 1D80000 that the chip decrypts
   from (byte-swapped words), its registers at 1D90000 (iomap_le): 0 ready,
   8 address low, A address high, C sub-key, E decrypted data (byte-swapped;
   the first read after an address write is a dummy 0). Model 3's CCrypto.
 - 317-0229 (Dead or Alive): MAME's model2_0229_mem. 32 KB of source RAM at
   1D80000, overlaid at 1D87FF0 (source address), 1D87FF4 (tables), 1D87FF8
   (data; the first read after a source write is a dummy 0); 1D8400C a
   status that toggles.
 - Daytona USA To The MAXX: reads at 240000-24FFFF (maxx_r).
 - Daytona USA GTX 2004: a banked protection ROM at 2C00000 (gtx_r).
 - Program patches (MAME's driver inits): Zero Gunner and Pilot Kids
   destroy their interrupt table, Power Sled (Main) is the relay set
   switched to main.
 - Last Bronx: the simulated geometrizer's mesh commands.
******************************************************************************/

void CModel2::InitExtras(const Game &game, const ROMSet &rom_set)
{
  auto is = [&](const char *n) { return game.name == n || game.parent == n; };
  auto patch32 = [&](uint32_t addr, uint32_t value)
  {
    if (addr + 4 <= m_program.size())
      for (int i = 0; i < 4; i++)
        m_program[addr + i] = uint8_t(value >> (8 * i));
  };

  m_extra = Extra::None;
  if (game.encryption_key)
  {
    m_extra = Extra::Crypt5881;
    m_protRAM.assign(0x10000, 0);
    m_crypt5881.Init(game.encryption_key, [this](uint32_t a) -> uint16_t
    {
      // MAME's crypt_read_callback: the word at 1D80000 + 2a, byte-swapped
      size_t o = (size_t(a) * 2) & 0xfffe;
      return uint16_t((m_protRAM[o] << 8) | m_protRAM[o + 1]);
    });
  }
  else if (is("doa"))
  {
    m_extra = Extra::Comp0229;
    m_protRAM.assign(0x8000, 0);
    m_comp0229.Init(Model2::C315_5838::Variant::SEGA_317_0229, [this](uint32_t a) -> uint16_t
    {
      // a 32 KB window of little-endian i960 RAM
      size_t o = (size_t(a) & 0x3fff) * 2;
      return uint16_t(m_protRAM[o] | (m_protRAM[o + 1] << 8));
    });
  }
  else if (game.name == "daytonam")
    m_extra = Extra::DaytonaMaxx;
  else if (game.name == "daytonagtx")
  {
    m_extra = Extra::DaytonaGtx;
    ROM prot = rom_set.get_rom("prot_data");
    m_protData.assign(0x200000, 0xFF);
    if (prot.size)
      prot.CopyTo(m_protData.data(), std::min<size_t>(prot.size, m_protData.size()));
  }

  if (is("zerogun"))
    patch32(0x700, 0x08000004);
  if (is("pltkids"))
    patch32(0x730, 0x08000004);
  if (game.name == "powsledm" && m_program.size() > 0x1585d)
  {
    m_program[0x1571c] = 0x01;   // main mode
    m_program[0x1584c] = 0x89;   // node ID 0x200 = main
    m_program[0x1585d] = 0xfd;   // inverted node ID
  }
  m_video3d.SetGeoMesh(is("lastbrnx"));
  m_video3d.SetGeoTopSkater(is("topskatr"));
}

bool CModel2::ExtraRead(uint32_t addr, uint32_t mask, uint32_t *data)
{
  switch (m_extra)
  {
  case Extra::Crypt5881:
    if (addr >= 0x01d80000 && addr < 0x01d90000)
    {
      *data = Get32(m_protRAM, addr - 0x01d80000);
      return true;
    }
    if (addr >= 0x01d90000 && addr < 0x01da0000)
    {
      uint32_t d = 0;
      if ((addr & 0xffff) == 0x000c && (mask & 0xffff0000))
      {
        // decrypt_le_r
        uint16_t v = 0;
        if (m_cryptFirstRead)
          m_cryptFirstRead = false;
        else
        {
          uint8_t *base = nullptr;
          v = m_crypt5881.Decrypt(&base);
          v = uint16_t((v >> 8) | (v << 8));
        }
        d |= uint32_t(v) << 16;
      }
      *data = d;   // ready (0: not busy) and the write-only registers read 0
      return true;
    }
    return false;

  case Extra::Comp0229:
    if (addr >= 0x01d80000 && addr < 0x01d88000)
    {
      if (addr == 0x01d87ff8)
      {
        // doa_prot_r, in each 16-bit lane read
        uint32_t d = 0;
        for (int lane = 0; lane < 2; lane++)
        {
          if (!(mask & (0xffffu << (16 * lane))))
            continue;
          uint16_t v = 0;
          if (m_doaDummy)
            m_doaDummy = false;
          else
            v = m_comp0229.DataRead();
          d |= uint32_t(v) << (16 * lane);
        }
        *data = d;
        return true;
      }
      if (addr == 0x01d8400c)
      {
        m_doaStatus = !m_doaStatus;   // doa_unk_r
        *data = m_doaStatus ? 0xffff : 0xfff0;
        return true;
      }
      *data = Get32(m_protRAM, addr - 0x01d80000);
      return true;
    }
    return false;

  case Extra::DaytonaMaxx:
    if (addr >= 0x00240000 && addr < 0x00250000)
    {
      uint32_t offset = (addr - 0x00240000) >> 2;
      if (offset <= 0x1f / 4)
      {
        if (mask == 0xffff0000)
        {
          // 16-bit protection reads
          m_maxxState = (m_maxxState + 1) & 0x0f;
          *data = !m_maxxState ? 0x00070000 : (m_maxxState & 0x2) ? 0 : 0x00040000;
          return true;
        }
        if (mask == 0xffffffff && offset == 0x22 / 4)
        {
          *data = 0x00ff0000;
          return true;
        }
      }
      *data = Get32(m_program, 0x040000 + (addr - 0x00240000));
      return true;
    }
    return false;

  case Extra::DaytonaGtx:
    if (addr >= 0x02c00000 && addr < 0x02d00000)
    {
      uint32_t d = 0;
      for (int i = 0; i < 4; i++)
      {
        if (!(mask & (0xffu << (8 * i))))
          continue;
        uint32_t offset = addr - 0x02c00000 + i;
        if (offset == 0xffffc)
          m_gtxState = 2;            // protection ROM overlay off
        else if (offset == 0xff00c || offset == 0xf0003)
          m_gtxState = 0;            // bank 0
        else if (offset == 0xff000)
          m_gtxState = 1;            // bank 1
        size_t o = size_t(m_gtxState) * 0x100000 + offset;
        uint8_t b = o < m_protData.size() ? m_protData[o] : 0xFF;
        d |= uint32_t(b) << (8 * i);
      }
      *data = d;
      return true;
    }
    return false;

  default:
    return false;
  }
}

bool CModel2::ExtraWrite(uint32_t addr, uint32_t data, uint32_t mask)
{
  switch (m_extra)
  {
  case Extra::Crypt5881:
    if (addr >= 0x01d80000 && addr < 0x01d90000)
    {
      uint32_t o = addr - 0x01d80000;
      uint32_t v = Get32(m_protRAM, o);
      v = (v & ~mask) | (data & mask);
      for (int i = 0; i < 4; i++)
        m_protRAM[o + i] = uint8_t(v >> (8 * i));
      return true;
    }
    if (addr >= 0x01d90000 && addr < 0x01da0000)
    {
      switch (addr & 0xffff)
      {
      case 0x0008:
        if (mask & 0x0000ffff)
        {
          m_crypt5881.SetAddressLow(uint16_t(data));   // addrlo_w
          m_cryptFirstRead = true;
        }
        if (mask & 0xffff0000)
        {
          m_crypt5881.SetAddressHigh(0);               // addrhi_w
          m_cryptFirstRead = true;
        }
        break;
      case 0x000c:
        if (mask & 0x0000ffff)
          m_crypt5881.SetSubKey(uint16_t(data));       // subkey_le_w
        break;
      default:
        break;
      }
      return true;
    }
    return false;

  case Extra::Comp0229:
    if (addr >= 0x01d80000 && addr < 0x01d88000)
    {
      if (addr == 0x01d87ff0)
      {
        m_comp0229.SourceWrite(data, mask);   // doa_source_w
        m_doaDummy = true;
        return true;
      }
      if (addr == 0x01d87ff4)
      {
        // table_w: a 16-bit handler, offset 0 in the low lane, 1 in the high
        if (mask & 0x0000ffff)
          m_comp0229.TableWrite(0, uint16_t(data));
        if (mask & 0xffff0000)
          m_comp0229.TableWrite(1, uint16_t(data >> 16));
        return true;
      }
      uint32_t o = addr - 0x01d80000;
      uint32_t v = Get32(m_protRAM, o);
      v = (v & ~mask) | (data & mask);
      for (int i = 0; i < 4; i++)
        m_protRAM[o + i] = uint8_t(v >> (8 * i));
      return true;
    }
    return false;

  default:
    return false;
  }
}

void CModel2::UpdateIOBoard(const uint8_t (&an)[8], uint8_t in0, uint8_t in1, uint8_t in2)
{
  for (int i = 0; i < 8; i++)
    m_dpram[i] = an[i];
  // the gear bits (Daytona's 4-speed shifter) are active high; the other
  // games' IN1 bits 4-6 are buttons, active low (Desert Tank: machine gun,
  // cannon)
  m_dpram[8] = (uint8_t) ~in0;
  m_dpram[9] = (m_game.inputs & Game::INPUT_SHIFT4) ? (uint8_t) ((~in1 & 0x8f) | (in1 & 0x70)) : (uint8_t) ~in1;
  m_dpram[10] = (uint8_t) ~in2;
  // the board's DIP switches (MAME: three banks, all off)
  m_dpram[0x0B] = m_dpram[0x0C] = m_dpram[0x0D] = 0xFF;
  // a fourth input port (Desert Tank reads it at boot; 0 there keeps it in
  // test mode): nothing pressed
  m_dpram[0x0E] = m_dpram[0x0F] = 0xFF;
  // Light guns (Virtua Cop's model1io2 board; MAME's fpga_r 0-8, which its
  // BIOS copies to 80-88): P1 Y, P1 X, P2 Y, P2 X (16 bits, little endian),
  // then the off-screen bits (0: P1, 1: P2)
  if (m_game.inputs & (Game::INPUT_GUN1 | Game::INPUT_GUN2))
  {
    for (int i = 0; i < 4; i++)
    {
      m_dpram[0x80 + i * 2] = uint8_t(m_gun[i]);
      m_dpram[0x81 + i * 2] = uint8_t(m_gun[i] >> 8);
    }
    m_dpram[0x88] = 0xfc | m_gunOffscreen;
  }

  if (m_ioBoardBootFrames > 0)
  {
    m_ioBoardBootFrames--;
    m_dpram[0x21] = 0;
    return;
  }
  if (m_dpram[0x20])
  {
    if (m_logIO)
      DebugLog("I/O board command %02X (%02X %02X %02X %02X)\n", m_dpram[0x20], m_dpram[0x1A], m_dpram[0x1B], m_dpram[0x1C], m_dpram[0x1D]);
    m_dpram[0x20] = 0;
  }
  m_dpram[0x21] = 0x40;
}


/******************************************************************************
 Running
******************************************************************************/

void CModel2::RunLine(void)
{
  m_lineEnd += LINE_TIME;

  for (int guard = 0; guard < 100000; guard++)
  {
    bool ready[2];
    ready[CPU_I960] = !m_halted[CPU_I960] && m_time[CPU_I960] < m_lineEnd;
    ready[CPU_COPRO] = !m_halted[CPU_COPRO] && !m_coproHeld && m_time[CPU_COPRO] < m_lineEnd;
    if (!ready[CPU_I960] && !ready[CPU_COPRO])
      break;

    CPUID cpu = (ready[CPU_I960] && (!ready[CPU_COPRO] || m_time[CPU_I960] <= m_time[CPU_COPRO])) ? CPU_I960 : CPU_COPRO;
    CPUID other = cpu == CPU_I960 ? CPU_COPRO : CPU_I960;
    int64_t limit = m_lineEnd;
    if (ready[other])
      limit = std::min(limit, m_time[other] + QUANTUM);

    m_running = cpu;
    if (cpu == CPU_I960)
    {
      int cycles = (int) std::max<int64_t>(1, (limit - m_time[cpu] + I960_TIME - 1) / I960_TIME);
      g_fixtureSliceBudget = cycles; g_fixtureSliceStart = m_time[CPU_I960];
      int done = m_i960.Run(cycles);
      if (m_indyEntryAbort) { m_running = CPU_NONE; return; }
      m_time[cpu] += int64_t(std::max(done, 1)) * I960_TIME;
      RunTimers();
    }
    else
    {
      const int unit = m_model2c ? TGPX4_TIME : m_model2b ? SHARC_TIME : TGP_TIME;
      int cycles = (int) std::max<int64_t>(1, (limit - m_time[cpu] + unit - 1) / unit);
      int done = m_model2c ? m_tgpx4.Run(cycles) : m_model2b ? m_sharc.Run(cycles) : m_tgp.Run(cycles);
      m_time[cpu] += int64_t(std::max(done, 1)) * unit;
    }
    m_running = CPU_NONE;
  }

  // Halted or held CPUs idle until the end of the line
  for (int i = 0; i < 2; i++)
    if (m_halted[i] || (i == CPU_COPRO && m_coproHeld))
      m_time[i] = std::max(m_time[i], m_lineEnd);
  RunTimers();

  // UART clock
  m_uartClockFrac += LINE_TIME;
  unsigned clocks = m_uartClockFrac / UART_TIME;
  m_uartClockFrac %= UART_TIME;
  if (clocks)
    m_uart.Clock(clocks);
}

// MAME's draw_framebuffer(): 15-bit pixels (blue in the low bits), 512 per
// line, the bank alternating with the frame, through the scroll colour table
// and gamma like the palette, placed by the tilemap chip's sync registers
void CModel2::DrawFrameBuffer(uint32_t *dest)
{
  const std::vector<uint16_t> &fb = m_fbVRAM[m_frameNumber & 1];
  const int xoffs = -m_video3d.CRTCXOffset();
  const int yoffs = (512 - 384) - m_video3d.CRTCYOffset();
  for (int y = 0; y < SCREEN_HEIGHT; y++)
  {
    for (int x = 0; x < SCREEN_WIDTH; x++)
    {
      uint16_t c = fb[unsigned((x + xoffs) + (y + yoffs) * 512) & (fb.size() - 1)];
      uint8_t r = m_gamma[(uint8_t) m_colorXlat[0x0080 / 2 + ((c >> 5) & 0x1f) * 0x100]];
      uint8_t g = m_gamma[(uint8_t) m_colorXlat[0x4080 / 2 + ((c >> 10) & 0x1f) * 0x100]];
      uint8_t b = m_gamma[(uint8_t) m_colorXlat[0x8080 / 2 + ((c >> 0) & 0x1f) * 0x100]];
      dest[size_t(y) * SCREEN_WIDTH + x] = 0xFF000000 | (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
    }
  }
}

void CModel2::BuildVideoFrame(void)
{
  const size_t pixels = size_t(SCREEN_WIDTH) * SCREEN_HEIGHT;
  m_video.valid = true;
  m_video.software = m_softwareRender;
  m_video.geometry.Clear();
  m_video.model2 = nullptr;
  m_video.model2Memory = nullptr;

  // If the scroll colour table was written, the whole palette changes
  if (m_paletteDirty)
  {
    for (unsigned i = 0; i < 0x1000; i++)
      UpdatePaletteEntry(i);
    m_paletteDirty = false;
  }

  // Tilemaps below the 3D: the backdrop (pen 0), tilemap B opaque, then A
  m_video.back.assign(pixels, m_palette[0]);
  m_tiles.DrawLayer(6, m_video.back.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, true, m_palette.data());
  m_tiles.DrawLayer(4, m_video.back.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, true, m_palette.data());
  m_tiles.DrawLayer(2, m_video.back.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, false, m_palette.data());
  m_tiles.DrawLayer(0, m_video.back.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, false, m_palette.data());

  // Render test mode: the i960 writes the picture into the frame buffer
  // itself (Last Bronx's title screen), shown in place of the 3D and covering
  // the tilemaps below it
  if (m_renderTestMode)
    DrawFrameBuffer(m_video.back.data());

  // HUD tilemaps, on transparent
  m_video.hud.assign(pixels, 0);
  m_tiles.DrawLayer(7, m_video.hud.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, false, m_palette.data());
  m_tiles.DrawLayer(5, m_video.hud.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, false, m_palette.data());
  m_tiles.DrawLayer(3, m_video.hud.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, false, m_palette.data());
  m_tiles.DrawLayer(1, m_video.hud.data(), SCREEN_WIDTH, SCREEN_WIDTH, SCREEN_HEIGHT, false, m_palette.data());

  if (!m_softwareRender)
  {
    // The GPU draws the 3D between the layers
    if (!m_renderTestMode)
    {
      // Wide screen: the renderer draws beyond the 4:3 picture, so viewports
      // at its left and right edges clip that much further out (from the
      // next frame's polygons on)
      m_video3d.SetWideExtension(m_render ? (int) std::ceil(m_render->WideExtension()) : 0);
      m_video.model2 = &m_video3d.BuildGPU();
      m_video.model2Quads = m_video3d.GPUQuads();
      m_video.model2Memory = &m_videoMemory;
    }
    return;
  }

  // MAME's screen_update(): tilemaps below, the 3D, tilemaps above
  std::vector<uint32_t> &img = m_video.softwareImage;
  img = m_video.back;
  if (!m_renderTestMode)
    m_video3d.Render(img.data(), SCREEN_WIDTH, SCREEN_HEIGHT);
  for (size_t i = 0; i < pixels; i++)
    if (m_video.hud[i] & 0xFF000000)
      img[i] = m_video.hud[i];
  for (auto &c : img)
    c |= 0xFF000000;
}

uint32_t CModel2::IndyNativeRoster() const
{
  const unsigned players = Get32(m_workRAM,INDY_RACE_COUNT);
  const unsigned size = m_comm.ReadShared(3), self = m_comm.ReadShared(2);
  if (m_comm.ReadShared(0) != 1 || size < 1 || size > Indy500Online::Cabinets ||
      !self || self > size || !players || players > size) return 0;
  if (players==1) return 1u<<IndyRaceEntry::RingIndex(self,size);
  // The ROM's join code freezes a map from in-race player ordinal to a
  // row in the native RX aggregate. The first byte in that row is its
  // native FF/FE cabinet ID. Lobby members not in the race are not ready seats.
  uint32_t mask = 0;
  for (unsigned i=0; i<players; ++i)
  {
    const unsigned row = Get32(m_workRAM,INDY_RACE_ROWS + 4*i);
    if (row >= size) return 0;
    const unsigned offset = INDY_RX_ROW+0x1c0*row;
    const unsigned id = m_comm.ReadShared(offset);
    if (!id || id > size) return 0;
    const uint32_t bit = 1u<<IndyRaceEntry::RingIndex(id,size);
    if (mask & bit) return 0;
    mask |= bit;
  }
  return mask;
}

uint32_t CModel2::DaytonaNativeRoster() const
{
  const unsigned size = m_comm.ReadShared(3), self = m_comm.ReadShared(2);
  if (m_comm.ReadShared(0) != 1 || size < 1 || size > DaytonaOnline::Cabinets ||
      !self || self > size) return 0;
  // Daytona has no per-race player selection: every cabinet in the
  // room participates, so the roster is all seats.
  return (1u << size) - 1;
}

bool CModel2::DaytonaEntryInstruction()
{
  // The ROM stores the next state value into workRAM 0x1090 at PC
  // 0x197c (stob instruction, address operand 0x1090 at 0x1980). The
  // race starts when 1090 transitions from 0x00080000 (start-your-
  // engines) to 0x00100000. The gate fires at 0x197c, before the
  // store executes. On Wait, skip the store (1090 stays at 0x00080000).
  // On Release, let the store execute (race starts).
  if (Get32(m_workRAM,DAYTONA_CHOOSE_STATE) != 0x00080000)
    return true; // not at the start-your-engines checkpoint
  switch (m_comm.GateDaytonaEntry(DaytonaNativeRoster(), m_frameNumber))
  {
  case CModel2Comm::Entry::Failed:
    m_daytonaEntryAbort = true;
    return false;
  case CModel2Comm::Entry::Wait:
    if (!m_daytonaEntryWaiting)
      m_daytonaHeldFrame = m_frameNumber;
    m_daytonaEntryWaiting = true;
    // Skip the store to 1090: return false so the I960 Run returns
    // without executing the instruction at 0x197c. The ROM PC
    // stays at 0x197c; the gate re-fires each frame until Release.
    return false;
  case CModel2Comm::Entry::Release:
    m_daytonaEntryWaiting = false;
    ++m_daytonaRace;
    return true; // execute the store: 1090 becomes 0x00100000 (race)
  }
  return false;
}

bool CModel2::IndyEntryInstruction()
{
  if (g_fixtureComm) std::fprintf(g_fixtureComm,"X 00000000 00000004 00000000 00000000\n");
  constexpr unsigned G4 = 20;
  if (m_i960.GetReg(G4) != 2) return true; // the ROM hasn't finished its animation yet
  if (Get32(m_workRAM,INDY_MODE) != 5 || Get32(m_workRAM,INDY_SUBMODE) != 6 ||
      Get32(m_workRAM,INDY_FLAG_PHASE) != 2 || Get32(m_workRAM,INDY_PHASE) != 2 ||
      Get32(m_workRAM,INDY_CAR_PHASE) != 2 || Get32(m_workRAM,INDY_PLAYING) != 0)
  {
    m_comm.FailIndyEntry("unexpected guest state at the pre-intro checkpoint");
    m_indyEntryAbort = true;
    return false;
  }
  switch (m_comm.GateIndyEntry(IndyNativeRoster(),Get32(m_workRAM,INDY_COURSE),m_frameNumber))
  {
  case CModel2Comm::Entry::Failed:
    m_indyEntryAbort = true;
    return false;
  case CModel2Comm::Entry::Wait:
    if (!m_indyEntryWaiting)
    {
      m_indyHeldFrame = m_frameNumber;
      m_indyFlagExtended = false;
    }
    m_indyEntryWaiting = true;
    // cmpibe 2,g4 normally branches to the intro. Defer only this local
    // comparison, using the ROM's existing wait path. It reloads the phase
    // next frame. No ROM/RAM patch; CPUs, native packets, and vblanks continue.
    m_i960.SetReg(G4,1);
    return true;
  case CModel2Comm::Entry::Release:
    m_indyEntryWaiting = false;
    ++m_indyRace;
    m_indyAuditIntro = m_indyAuditTrack = m_indyAuditGo = m_indyAuditReturn = true;
    return true; // execute the successful original compare as-is
  }
  return false;
}

void CModel2::AuditIndyEntryFrame()
{
  if (m_indyAuditReturn && Get32(m_workRAM,INDY_MODE) == 3)
  {
    m_indyAuditIntro = m_indyAuditTrack = m_indyAuditGo = m_indyAuditReturn = false;
    InfoLog("INDY 500 ENTRY ATTRACT_RETURN race=%u frame=%llu", m_indyRace, (unsigned long long)(m_frameNumber-1));
  }
  if (!(m_indyAuditIntro || m_indyAuditTrack || m_indyAuditGo) ||
      Get32(m_workRAM,INDY_MODE) != 5 || Get32(m_workRAM,INDY_SUBMODE) != 7) return;
  // This is render-submission evidence, not a scanout timestamp or a gate.
  // The ROM starts the intro jobs before it shows the running track camera.
  const auto frame = (unsigned long long)(m_frameNumber-1);
  if (m_indyAuditIntro)
  {
    m_indyAuditIntro = false;
    InfoLog("INDY 500 ENTRY INTRO_SUBMITTED race=%u frame=%llu clock_us=%llu", m_indyRace, frame, (unsigned long long)IndyAuditUs());
  }
  if (m_indyAuditTrack && Get32(m_workRAM,INDY_FLAG_PHASE) == 3 && Get32(m_workRAM,INDY_CAR_PHASE) == 3)
  {
    m_indyAuditTrack = false;
    InfoLog("INDY 500 ENTRY TRACK_SUBMITTED race=%u frame=%llu clock_us=%llu", m_indyRace, frame, (unsigned long long)IndyAuditUs());
    if (m_indyEntryDump) m_indyIntroShot = m_frameNumber;
  }
  if (m_indyAuditGo && Get32(m_workRAM,INDY_CAR_PHASE) == 4 && Get32(m_workRAM,INDY_PLAYING) == 1 &&
      Get32(m_workRAM,INDY_GO_HUD) == 3)
  {
    // Confirm the stock GO tiles without hooking that branch or changing it.
    uint32_t hash = 2166136261u;
    for (unsigned y=104; y<160; y+=2)
      for (unsigned x=184; x<312; x+=2)
        hash = (hash ^ unsigned((m_video.hud[y*SCREEN_WIDTH+x] & 0xff000000u) != 0)) * 16777619u;
    if (hash==0x2b4efdab)
    {
      m_indyAuditGo = false;
      InfoLog("INDY 500 ENTRY GO_OBSERVED race=%u frame=%llu clock_us=%llu time_left=%u", m_indyRace, frame,
              (unsigned long long)IndyAuditUs(), Get32(m_workRAM,0x44700));
      if (m_indyEntryDump) m_indyRaceShot = m_frameNumber+429;
    }
  }
}

bool CModel2::IndyMotionRaceActive() const
{
  return Get32(m_workRAM,INDY_MODE)==5 && Get32(m_workRAM,INDY_SUBMODE)==7 &&
    Get32(m_workRAM,INDY_CAR_PHASE)==4 && Get32(m_workRAM,INDY_PLAYING)==1;
}

void CModel2::ClearIndyMotion()
{
  m_indyLocalCollision.Clear();
  m_indyAiLocalCollision.Clear();
  g_liveCollisionHistory.Clear(); // lab state must not cross reset, load or session boundary
  m_indyActors={};
  m_indyDraw={};
  m_indyUdpPeers={};
  m_indyUdpFrameUs=0;
  m_indyUdpSent=false;
  m_indyMotionActive=false;
  m_indyMotionRoster=0;
}

void CModel2::UpdateIndyMotionFrame()
{
  const unsigned players=Get32(m_workRAM,INDY_RACE_COUNT);
  const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
  const uint32_t roster=IndyMotionRaceActive() && !m_comm.OnlineSessionFailed() &&
    local<players && players>1 ? IndyNativeRoster() : 0;
  if (m_indyMotionRoster!=roster) ClearIndyMotion();
  if (!roster) return;
  const unsigned self=m_comm.ReadShared(2);
  const unsigned row=Get32(m_workRAM,INDY_RACE_ROWS+local*4);
  if (row>=m_comm.ReadShared(3) || m_comm.ReadShared(INDY_RX_ROW+row*IndyMotion::RowBytes)!=self)
  {
    if (m_indyMotionActive) ClearIndyMotion();
    return;
  }
  m_indyMotionRoster=roster;
  m_indyMotionActive=m_indyMotionEnabled || m_indyMotionTrace;
  const auto race=m_comm.IndyUdpRace();
  const bool udp=m_indyUdpEnabled && race && race.roster==roster && race.course==Get32(m_workRAM,INDY_COURSE) && m_comm.IndyUdpActive();
  const bool trace=m_indyMotionTrace && m_indyMotionTraceRows<INDY_MAX_TRACE_ROWS;
  m_indyUdpFrameUs=0;
  if (!trace && !udp) return;
  const uint64_t us=IndyAuditUs();
  constexpr unsigned TxBase=0x2000;
  const uint32_t tick=IndySharedWord(m_comm,TxBase+IndyMotion::TickOffset);
  const bool send=udp && (!m_indyUdpSent || m_indyUdpSentTick!=tick);
  IndyPoseUdp::Packet poses{race,tick,uint8_t(self),0};
  for (unsigned slot=0;(trace || send) && local+slot*players<IndyMotion::MaxActors;++slot)
  {
    const unsigned off=TxBase+IndyMotion::PayloadOffset+IndyMotion::RecordBytes*slot;
    const IndyMotion::Vec p{IndyFloat(IndySharedWord(m_comm,off)),IndyFloat(IndySharedWord(m_comm,off+8))};
    if (!IndyMotion::ValidPosition(p)) continue;
    const unsigned yaw=IndySharedWord(m_comm,off+12)>>16;
    if (send && slot<IndyPoseUdp::Slots && std::abs(IndyFloat(IndySharedWord(m_comm,off+4)))<1024)
    {
      poses.mask|=uint8_t(1u<<slot);
      poses.poses[slot]={p,uint16_t(yaw)};
    }
    if (trace && m_indyMotionTraceRows<INDY_MAX_TRACE_ROWS)
    {
      std::fprintf(m_indyMotionTrace,"tx,%llu,%llu,%u,%u,%u,%u,%.9g,%.9g,%u,%.9g,%.9g,%u,0,%u,0,0,0\n",
        (unsigned long long)m_frameNumber,(unsigned long long)us,self,self,slot,tick,p.x,p.z,yaw,p.x,p.z,yaw,unsigned(m_indyMotionEnabled));
      ++m_indyMotionTraceRows;
    }
  }
  if (trace && m_frameNumber%60==0) std::fflush(m_indyMotionTrace);
  if (send && poses.mask)
  {
    m_comm.SendIndyPose(IndyPoseUdp::Encode(poses),us);
    m_indyUdpSent=true;
    m_indyUdpSentTick=tick;
  }
  if (udp && m_indyMotionEnabled)
  {
    const unsigned count=m_comm.ReadShared(3);
    for (unsigned peer=1;peer<=count;++peer)
      if (peer!=self && (roster & (1u<<IndyRaceEntry::RingIndex(peer,count))))
        m_comm.LatestIndyPose(peer,m_indyUdpPeers[peer-1]);
    m_indyUdpFrameUs=IndyAuditUs();
  }
}

void CModel2::CaptureIndyMotion(uint32_t actor,uint32_t source)
{
  const int index=IndyActorIndex(actor);
  if (index<0) return;
  auto& car=m_indyActors[index];
  car.sample={}; car.racePick={};
  if (!IndyMotionRaceActive()) return;
  const unsigned ofs=actor-0x500000;
  if (Get32(m_workRAM,ofs+0xa4)!=unsigned(index)) return;
  const unsigned owner=Get32(m_workRAM,ofs+4);
  const unsigned count=m_comm.ReadShared(3), self=m_comm.ReadShared(2);
  if (owner>=IndyMotion::MaxSeats || count<2 || count>IndyMotion::MaxSeats || !self || self>count) return;
  const unsigned row=Get32(m_workRAM,INDY_RACE_ROWS+owner*4);
  const auto src=IndyMotion::FindRecord(unsigned(index),owner,Get32(m_workRAM,INDY_RACE_COUNT),
      Get32(m_workRAM,INDY_LOCAL_ACTOR),row,count,source);
  if (!src) return;
  const unsigned base=IndyMotion::Rx+src.row*IndyMotion::RowBytes;
  const unsigned peer=m_comm.ReadShared(base);
  if (!peer || peer>count || peer==self || !(m_indyMotionRoster&(1u<<IndyRaceEntry::RingIndex(peer,count))) ||
      !(m_comm.ReadShared(base+0x19)&2)) return;
  const unsigned off=base+IndyMotion::PayloadOffset+src.slot*IndyMotion::RecordBytes;
  IndyMotion::Pose raw{{IndyFloat(IndySharedWord(m_comm,off)),IndyFloat(IndySharedWord(m_comm,off+8))},
                     uint16_t(IndySharedWord(m_comm,off+12)>>16)};
  const float y=IndyFloat(IndySharedWord(m_comm,off+4));
  if (!IndyMotion::ValidPosition(raw.p) || !(std::abs(y)<1024)) return;
  const auto udp=m_comm.IndyRemoteMotion(src.row,src.slot);
  car.sample={raw,udp.sampleUs ? udp.tick : IndySharedWord(m_comm,base+IndyMotion::TickOffset),peer,src.slot};
  car.frame=m_frameNumber;
  const auto now=(udp.sampleUs || m_indyUdpEnabled) ? IndyAuditUs() : 0;
  if (m_indyUdpEnabled)
  {
    const uint16_t state=uint16_t(m_comm.ReadShared(off+18) | (unsigned(m_comm.ReadShared(off+19))<<8));
    car.racePick=m_comm.IndyRaceDrawPick(src.row,car.sample,state,now);
  }
  // Native UDP supplies a timed source sample. The reliable ring path still
  // uses its original, approximate age hint.
  car.lead=std::min(IndyMotion::MaxLead,udp.sampleUs && now>=udp.sampleUs ? (now-udp.sampleUs)/m_comm.FramePeriodUs() :
    double(src.row+1)+m_comm.IndyPresentationAgeUs(src.row)/m_comm.FramePeriodUs());
}

uint32_t CModel2::IndyMotionRead(uint32_t pc,uint32_t addr,uint32_t native)
{
  if (pc==INDY_POSE_RX_PC)
  {
    // Passive capture when ab340 reads the native actor's RX source pointer.
    CaptureIndyMotion(addr-0x15c,native);
    return native;
  }
  const uint32_t fp=m_i960.GetReg(CI960::REG_FP);
  if (pc==INDY_DRAW_X_PC)
  {
    m_indyDraw={};
    const uint32_t actor=addr-0x124;
    const int index=IndyActorIndex(actor);
    if (index<0 || !IndyMotionRaceActive()) return native;
    auto& car=m_indyActors[index];
    if (!car.sample.peer || m_frameNumber-car.frame>1) return native;
    const auto& raw=car.sample.pose;
    const uint32_t ofs=actor-0x500000;
    if ((Get32(m_workRAM,ofs+0x11c)&15)!=1)
    {
      // Leave special poses and the draw routine's positional sound effects
      // (states 2 and 4) entirely native.
      car.predictor.Clear(); car.udpPredictor.Clear(); car.udpBlend.Clear();
      return native;
    }
    // If vblank fell in the middle of the guest copy, don't draw a half pose.
    if (IndyFloat(native)!=raw.p.x || IndyFloat(Get32(m_workRAM,ofs+0x12c))!=raw.p.z ||
        uint16_t(Get32(m_workRAM,ofs+0x134))!=raw.yaw) return native;
    IndyMotion::Pose shown=raw;
    IndyPoseUdp::Selection pick;
    unsigned udp=0;
    if (m_indyMotionEnabled)
    {
      const unsigned local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
      if (local>=IndyMotion::MaxSeats) return native;
      const uint32_t localOfs=INDY_ACTOR_BASE-0x500000+local*INDY_ACTOR_STRIDE;
      shown=car.predictor.Step(car.sample,m_frameNumber,car.lead,m_indySmoothing);
      if (m_indyUdpEnabled)
      {
        if (m_indyUdpFrameUs)
          pick=IndyPoseUdp::Pick(car.sample,m_indyUdpPeers[car.sample.peer-1],m_indyUdpFrameUs);
        else
          pick=car.racePick;
        IndyMotion::Pose udpPose{};
        if (pick)
          udpPose=car.udpPredictor.Step(pick.pose,m_frameNumber,double(pick.age)/m_comm.FramePeriodUs(),m_indySmoothing);
        const bool raceLane=!m_indyUdpFrameUs && m_comm.IndyRaceUdpEnabled();
        shown=car.udpBlend.Step(car.sample,shown,pick ? &udpPose : nullptr,m_frameNumber,raceLane);
        udp=pick ? 1 : car.udpBlend.Weight() ? 2 : 0;
        if (udp==1 && !m_indyUdpLogged)
        {
          InfoLog("INDY 500 pose UDP: fresh remote snapshots used for drawing only.");
          m_indyUdpLogged=true;
        }
      }
      shown=IndyMotion::NearLocal(raw,shown,
        {IndyFloat(Get32(m_workRAM,localOfs+0x0c)),IndyFloat(Get32(m_workRAM,localOfs+0x14))});
    }
    m_indyDraw={actor,fp,m_frameNumber,car.sample,shown,car.lead,udp,pick.gap,pick.age};
    // The native car draw routine takes these operands into its pushed TGP
    // transform and pops it at the end. No authoritative pose, collision
    // input, lap state, comm byte, car type, pitch or height is written here.
    return m_indyMotionEnabled ? IndyFloatBits(float(shown.p.x)) : native;
  }
  if (!m_indyDraw.actor || fp!=m_indyDraw.fp || m_frameNumber-m_indyDraw.frame>1) return native;
  if (pc==INDY_DRAW_Z_PC && addr==m_indyDraw.actor+0x12c)
    return m_indyMotionEnabled ? IndyFloatBits(float(m_indyDraw.pose.p.z)) : native;
  if (pc==INDY_DRAW_YAW_PC && addr==m_indyDraw.actor+0x134)
  {
    const auto draw=m_indyDraw;
    m_indyDraw={};
    if (m_indyMotionTrace && m_indyMotionTraceRows<INDY_MAX_TRACE_ROWS)
    {
      const auto& raw=draw.sample.pose;
      const auto& p=draw.pose;
      std::fprintf(m_indyMotionTrace,"draw,%llu,%llu,%u,%u,%u,%u,%.9g,%.9g,%u,%.9g,%.9g,%u,%.3f,%u,%u,%u,%.3f\n",
        (unsigned long long)draw.frame,(unsigned long long)IndyAuditUs(),unsigned(m_comm.ReadShared(2)),
        draw.sample.peer,draw.sample.slot,draw.sample.tick,raw.p.x,raw.p.z,unsigned(raw.yaw),
        double(float(p.p.x)),double(float(p.p.z)),unsigned(p.yaw),draw.lead,unsigned(m_indyMotionEnabled),
        draw.udp,draw.udpGap,draw.udpAgeUs/1000.0);
      ++m_indyMotionTraceRows;
    }
    return m_indyMotionEnabled ? uint32_t(IndyMotion::SignedYaw(draw.pose.yaw)) : native;
  }
  return native;
}

bool CModel2::PrepareIndyRelayRole()
{
  if (m_comm.OnlineSessionFailed()) return false;
  const unsigned seat = m_comm.IndyRelaySeat();
  if (!seat) return false; // do not boot with a Standalone/duplicate role

  const uint32_t options = m_config["NetNativeRoomOptions"].ValueAsDefault<unsigned>(0);
  auto image = m_eeprom.GetImage();
  if (!Indy500Online::ConfigureRelayEeprom(image,seat-1,options))
  {
    // The verified ROM creates the default settings on a blank EEPROM.
    // Let that boot run, then configure the initialized image and reboot.
    if (++m_indyBootstrapFrames < 1800) return true;
    return m_comm.FailIndyEntry("native settings EEPROM did not initialize");
  }
  m_eeprom.SetImage(image);
  m_indyRoleConfigured = true;
  if (m_indyBootstrapFrames) Reset();
  InfoLog("INDY 500 Online: assigned %s / CABINET ID %u (session only%s).",
          seat == 1 ? "MASTER" : "SLAVE", seat, m_indyBootstrapFrames ? ", initialized EEPROM" : "");
  if (options & NativeRoomSettings::Enabled)
    InfoLog("INDY 500 Online: room settings: Difficulty=%s, Race mode=%s, Handicap=%s.",
            NativeRoomSettings::DifficultyName(Indy500Online::Game,NativeRoomSettings::Difficulty(options)),
            NativeRoomSettings::ModeName(Indy500Online::Game,NativeRoomSettings::Mode(options)),
            NativeRoomSettings::HasIndyHandicap(options) ? "On" : "Off");
  return true;
}

void CModel2::ClearSrallycMotion()
{
  if (m_srallycServed || m_srallycMissed)
  {
    const uint64_t total=m_srallycServed+m_srallycMissed;
    InfoLog("Sega Rally local control: %llu of %llu own-car reads served from live "
            "local data (%.1f%%), %llu left on the relay echo.",
            (unsigned long long) m_srallycServed, (unsigned long long) total,
            total ? 100.0*double(m_srallycServed)/double(total) : 0.0,
            (unsigned long long) m_srallycMissed);
  }
  m_srallycServed=0;
  m_srallycMissed=0;
  m_srallycScene={};
  m_srallycPredictors={};
  m_srallycMotionRx={};
  m_srallycTracedFrame={};
}

void CModel2::TraceSrallyc(const char* kind,unsigned self,const SrallycMotion::Row& row,
                         const SrallycMotion::Draw& draw,uint32_t site)
{
  if (!m_srallycTrace || m_srallycTraceRows>=80000) return;
  std::fprintf(m_srallycTrace,
    "%s,%llu,%llu,%u,%u,%u,%u,%u,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u,%u,%u,%.3f,%u,%x,%llx\n",
    kind,(unsigned long long)m_frameNumber,(unsigned long long)IndyAuditUs(),
    self,row.seat,row.scene.race,row.scene.course,row.scene.part,row.pose.p.x,row.pose.p.z,row.pose.yaw,
    row.velocity.x,row.velocity.z,draw.tcp.p.x,draw.tcp.p.z,draw.shown.p.x,draw.shown.p.z,draw.shown.yaw,
    unsigned(m_srallycPrediction),draw.udp.gap,draw.udp.seq,draw.udp.age/1000.0,draw.weight,site,(unsigned long long)row.key);
  ++m_srallycTraceRows;
}

void CModel2::UpdateSrallycMotion()
{
  using namespace SrallycMotion;
  const auto local=m_comm.SrallycMotionRow(Tx);
  if (!local || local.scene!=m_srallycScene) ClearSrallycMotion();
  if (!local) { m_srallycRaceLive=false; return; }
  m_srallycScene=local.scene;
  m_srallycRaceLive=local.scene.race!=0;
  for (unsigned row=0;row<SrallycOnline::Cabinets-1;++row)
  {
    const auto peer=m_comm.SrallycMotionRow(Rx+row*RowBytes);
    if (m_srallycPrediction && peer && peer.scene==local.scene)
      m_comm.LatestSrallycPose(peer.seat,m_srallycMotionRx[peer.seat-1]);
  }
  TraceSrallyc("owner",local.seat,local,{local.pose,local.pose},0);
  if (m_srallycTrace && m_frameNumber%32==0) std::fflush(m_srallycTrace);
}

// The drawn local car: position and yaw come from the live local row, which
// the emulated game updates every frame, not from the network echo.
SrallycMotion::Row CModel2::SrallycMotionRowLocal(const SrallycMotion::Row& live)
{
  SrallycMotion::Row out=live;
  return out;
}

uint32_t CModel2::SrallycDrawRead(unsigned offset,uint32_t native)
{
  using namespace SrallycMotion;
  const uint32_t pc=m_i960.GetPIP();
  const RallyDrawSite* site=nullptr;
  for (const auto& s:RallyDrawSites) if (s.pc==pc) {site=&s;break;}
  if (!site || m_i960.GetReg(2)!=site->ret || Get32(m_workRAM,pc-0x500000)!=site->instruction) return native;
  const auto local=m_comm.SrallycMotionRow(Tx);
  auto row=m_comm.SrallycMotionRow(offset-site->field);
  // Decouple the local car from the relay round trip. The ROM reads this
  // cabinet's own car from the RX echo row, which only becomes current once
  // the frame has travelled out to the relay and back. Serve the live local
  // row for those reads instead. The ring image itself is never modified, so
  // the other cabinets still receive the native sequence.
  if (m_srallycLocalDraw && local && row && local.seat==row.seat)
    row=SrallycMotionRowLocal(local);
  if (!local || !row || local.seat==row.seat || row.scene!=local.scene) return native;
  const double original=site->field==0x28 ? row.pose.p.x : site->field==0x30 ? row.pose.p.z : row.pose.yaw;
  if (FloatBits(float(original))!=native) return native;
  if (local.scene!=m_srallycScene)
  {
    ClearSrallycMotion();
    m_srallycScene=local.scene;
  }
  const auto draw=m_srallycPrediction ? m_srallycPredictors[row.seat-1].Step(row,local,m_srallycMotionRx[row.seat-1],m_frameNumber,IndyAuditUs(),m_comm.FramePeriodUs()) :
    Draw{row.pose,row.pose};
  if ((pc==0x5c2d20 || pc==0x5d09b0) && m_srallycTracedFrame[row.seat-1]!=m_frameNumber)
  {
    m_srallycTracedFrame[row.seat-1]=m_frameNumber;
    TraceSrallyc("draw",local.seat,row,draw,pc);
  }
  if (!m_srallycPrediction) return native;
  const double display=site->field==0x28 ? draw.shown.p.x : site->field==0x30 ? draw.shown.p.z : draw.shown.yaw;
  return FloatBits(float(display));
}

namespace
{
struct DaytonaOperand { uint32_t pc,ret,op,field,mask; unsigned axis; };
// Four native car-body LOD paths: translate (0x1212), then base Y
// rotation (0x1515); g8 is that mesh's actor. Do not touch the later
// +0x272 reads used to form relative wheel/body angles, or the marker,
// shadow, sorting, camera, collision or track-database paths.
constexpr DaytonaOperand DaytonaBody[] = {
  {0x086e8,0x08354,0x901e201c,0x01c,0xffffffff,0},
  {0x086f0,0x08354,0x902e2024,0x024,0xffffffff,1},
  {0x08718,0x08354,0xc8562272,0x270,0xffff0000,2},
  {0x08ae0,0x08384,0x901e201c,0x01c,0xffffffff,0},
  {0x08ae8,0x08384,0x902e2024,0x024,0xffffffff,1},
  {0x08b10,0x08384,0xc8562272,0x270,0xffff0000,2},
  {0x08ed4,0x083b4,0x901e201c,0x01c,0xffffffff,0},
  {0x08edc,0x083b4,0x902e2024,0x024,0xffffffff,1},
  {0x08f04,0x083b4,0xc8562272,0x270,0xffff0000,2},
  {0x092b0,0x083e0,0x901e201c,0x01c,0xffffffff,0},
  {0x092b8,0x083e0,0x902e2024,0x024,0xffffffff,1},
  {0x092e0,0x083e0,0xc8562272,0x270,0xffff0000,2},
};
bool DaytonaMotionCode(const std::vector<uint8_t>& program)
{
  // The full program CRC is checked before a Daytona board connection.
  for (const auto& op:DaytonaBody) if (Get32(program,op.pc)!=op.op) return false;
  return Get32(program,0x1a83c)==0x090001ac && Get32(program,0x1ab7c)==0x09000018 &&
    Get32(program,0x1ab8c)==0x14fffe8c && Get32(program,0x1aa74)==0x901ba01c &&
    Get32(program,0x1aa80)==0x921b601c &&
    Get32(program,0x1aa84)==0x92236020 && Get32(program,0x1aa88)==0x922b6024 &&
    Get32(program,0x1aabc)==0xca236272 && Get32(program,0x08704)==0x92f6e120 &&
    Get32(program,0x08afc)==0x92f6e120 && Get32(program,0x08ef0)==0x92f6e120 &&
    Get32(program,0x092cc)==0x92f6e120 && Get32(program,0x08724)==0x92f6e150 &&
    Get32(program,0x08b1c)==0x92f6e150 && Get32(program,0x08f10)==0x92f6e150 &&
    Get32(program,0x092ec)==0x92f6e150;
}
}

void CModel2::ClearDaytonaMotion()
{
  m_daytonaScene={};m_daytonaActors={};m_daytonaPredictors={};
  m_daytonaTracedRoster=0;
  m_comm.DaytonaRaceScene({});
}

DaytonaMotion::Scene CModel2::DaytonaScene() const
{
  using namespace DaytonaMotion;
  const unsigned self=m_comm.DaytonaMotionSeat();
  if (!self || Get32(m_workRAM,0x1090)!=RaceState ||
      Get32(m_workRAM,0x1220)!=ActorBase || Get32(m_workRAM,0x1224)!=ActorBase+ActorStride ||
      m_workRAM[0x40001]!=m_comm.DaytonaMotionCount() || m_workRAM[0x40002]!=self ||
      DaytonaActorSeat(ActorBase)!=self || m_workRAM[0x10f8]>=3)
    return {};
  return {m_daytonaEpoch?m_daytonaEpoch:1,m_workRAM[0x10f8]};
}

unsigned CModel2::DaytonaActorSeat(uint32_t actor) const
{
  using namespace DaytonaMotion;
  if (actor<ActorBase || actor>=ActorBase+ActorStride*DaytonaOnline::Cabinets || (actor-ActorBase)%ActorStride) return 0;
  const unsigned car=m_workRAM[actor-0x500000+4];
  const auto live=Get32(m_workRAM,0x40030);
  if (car>=DaytonaOnline::Cabinets || !(live&(1u<<car))) return 0;
  // Actor ordinals index the ROM's car-to-link-ID map; they are not a
  // relay-assigned seat number (even when they coincide in a two-car race).
  const unsigned seat=m_workRAM[0x40028+car], count=m_comm.DaytonaMotionCount();
  if (!seat || seat>count) return 0;
  for (unsigned i=0;i<DaytonaOnline::Cabinets;++i)
    if (i!=car && (live&(1u<<i)) && m_workRAM[0x40028+i]==seat) return 0;
  return seat;
}

DaytonaMotion::Pose CModel2::DaytonaActorPose(uint32_t actor) const
{
  using namespace DaytonaMotion;
  const unsigned o=actor-0x500000;
  return {{AsFloat(Get32(m_workRAM,o+0x1c)),AsFloat(Get32(m_workRAM,o+0x24))},
          Angle(uint16_t(Get32(m_workRAM,o+0x270)>>16))};
}

void CModel2::TraceDaytona(const char* kind,unsigned self,const DaytonaMotion::Row& row,DaytonaMotion::Pose native,
                          const DaytonaMotion::Draw& p,double nearest,uint32_t pc)
{
  if (!m_daytonaTrace || m_daytonaTraceRows>=120000) return;
  std::fprintf(m_daytonaTrace,
    "%s,%llu,%llu,%u,%u,%u,%u,%u,%016llx,%.7f,%.7f,%.7f,%.7f,%.7f,%.7f,%.7f,%.7f,%.7f,%.7f,%u,%u,%u,%.3f,%u,%06x,%.7f\n",
    kind,(unsigned long long)m_frameNumber,(unsigned long long)IndyAuditUs(),self,row.seat,row.scene.epoch,row.scene.course,unsigned(row.tick),
    (unsigned long long)row.key,native.p.x,native.p.z,native.yaw,row.pose.p.x,row.pose.p.z,p.tcp.p.x,p.tcp.p.z,p.shown.p.x,p.shown.p.z,p.shown.yaw,
    unsigned(m_daytonaPrediction),p.udp.gap,p.udp.seq,p.udp.age/1000.,p.weight,pc,nearest);
  ++m_daytonaTraceRows;
}

void CModel2::UpdateDaytonaMotion()
{
  using namespace DaytonaMotion;
  auto scene=DaytonaScene();
  if (scene!=m_daytonaScene)
  {
    ClearDaytonaMotion();
    if (scene)
    {
      if (++m_daytonaEpoch==0) ++m_daytonaEpoch;
      scene.epoch=m_daytonaEpoch;
      m_daytonaScene=scene;m_comm.DaytonaRaceScene(scene);
      InfoLog("Daytona USA motion: native race %u, course %u.",scene.epoch,scene.course);
    }
  }
  if (!m_daytonaTrace || !scene) return;
  const auto live=Get32(m_workRAM,0x40030)&0xffu;
  uint64_t mapped=live;
  for (unsigned i=0;i<DaytonaOnline::Cabinets;++i) mapped|=uint64_t(m_workRAM[0x40028+i]&15u)<<(8+4*i);
  if (mapped!=m_daytonaTracedRoster)
  {
    m_daytonaTracedRoster=mapped;
    InfoLog("Daytona USA lab: native race %u roster mask=0x%02x, car-to-link map=0x%08x (car 1 low).",
            scene.epoch,live,unsigned(mapped>>8));
  }
  const unsigned self=m_comm.DaytonaMotionSeat();
  const auto row=m_comm.DaytonaRow(Tx,self,scene);
  if (!row || DaytonaActorSeat(ActorBase)!=self) return;
  const auto pose=DaytonaActorPose(ActorBase);
  if (Valid(pose)) TraceDaytona("owner",self,row,pose,{pose,pose},0,0);
}

void CModel2::ObserveDaytonaCopy(unsigned offset)
{
  using namespace DaytonaMotion;
  const uint32_t rip=m_i960.GetReg(2);
  // The first actor returns to the RX caller at 1a840. The in-loop native
  // extrapolator leaves RIP at 1ab80 for the following actors in that list.
  if ((offset-Rx)%RowBytes!=0x5c || (rip!=0x01a840 && rip!=0x01ab80) || DaytonaScene()!=m_daytonaScene) return;
  const uint32_t actor=m_i960.GetReg(13);
  const unsigned peer=DaytonaActorSeat(actor), self=m_comm.DaytonaMotionSeat();
  if (!self || !peer || peer==self || actor==ActorBase || m_i960.GetReg(16)!=peer) return;
  auto& certificate=m_daytonaActors[peer-1];
  const auto row=m_comm.DaytonaRow(offset-0x5c,peer,m_daytonaScene);
  if (m_daytonaTrace && row && (row.key!=certificate.row.key || certificate.address!=actor))
    TraceDaytona("copy",self,row,row.pose,{row.pose,row.pose},0,0x01aa74);
  if (certificate.address!=actor)
  {
    certificate={};
    m_daytonaPredictors[peer-1].Clear();
  }
  certificate.row=row;certificate.address=actor;certificate.copied=m_frameNumber;
}

uint32_t CModel2::DaytonaDrawRead(uint32_t addr,uint32_t mask,uint32_t native)
{
  using namespace DaytonaMotion;
  if (!m_daytonaScene) return native;
  const uint32_t actor=m_i960.GetReg(24);
  if (actor<=ActorBase || actor>=ActorBase+ActorStride*DaytonaOnline::Cabinets) return native;
  const auto pc=m_i960.GetPIP();
  const DaytonaOperand* item=nullptr;
  for (const auto& op:DaytonaBody) if (op.pc==pc) {item=&op;break;}
  if (!item || actor+item->field!=addr || mask!=item->mask || (actor-ActorBase)%ActorStride ||
      DaytonaScene()!=m_daytonaScene) return native;
  // Some LODs can first draw a native tag, leaving its call site's RIP in
  // r2 before the body continuation. Both paths originate at the same
  // ROM-verified visible actor/LOD loop; never apply to the tag's loads.
  const uint32_t rip=m_i960.GetReg(2);
  if (rip!=item->ret && !(item->ret==0x08384 && rip==0x08ad4) &&
                        !(item->ret==0x083b4 && rip==0x08ec8) &&
                        !(item->ret==0x08354 && rip==0x086dc) &&
                        !(item->ret==0x083e0 && rip==0x092a4)) return native;
  const unsigned peer=DaytonaActorSeat(actor), self=m_comm.DaytonaMotionSeat();
  if (!self || !peer || peer==self) return native;
  auto& c=m_daytonaActors[peer-1];
  // The game can advance that same certified actor on intervening frames
  // without another RX copy. Keep the binding briefly, never across a
  // different actor, room/track/race, native roster or long copy outage.
  if (!c.row || c.address!=actor || c.row.scene!=m_daytonaScene || m_frameNumber<c.copied || m_frameNumber-c.copied>5)
    return native;
  if (item->axis==0 && c.drawn!=m_frameNumber)
  {
    const auto p=DaytonaActorPose(actor);
    if (!Valid(p)) return native;
    const auto local=DaytonaActorPose(ActorBase);
    if (!Valid(local) || DaytonaActorSeat(ActorBase)!=self) return native;
    double nearest=(p.p-local.p).Length();
    for (unsigned i=1;i<DaytonaOnline::Cabinets;++i)
    {
      const auto a=ActorBase+i*ActorStride;
      if (a==actor || !DaytonaActorSeat(a)) continue;
      const auto other=DaytonaActorPose(a);
      if (Valid(other)) nearest=std::min(nearest,(p.p-other.p).Length());
    }
    if (m_daytonaPrediction) m_comm.LatestDaytonaPose(peer,c.udp);
    c.draw=m_daytonaPrediction ? m_daytonaPredictors[peer-1].Step(c.row,p,nearest,c.udp,m_frameNumber,IndyAuditUs(),m_comm.FramePeriodUs()) : Draw{p,p};
    c.drawn=m_frameNumber;c.yaw=int(std::lround(Turn(c.draw.shown.yaw,p.yaw)/AngleUnit));
    TraceDaytona("draw",self,c.row,p,c.draw,nearest,pc);
  }
  if (!m_daytonaPrediction || c.drawn!=m_frameNumber) return native;
  if (item->axis==2) return (native&0xffffu)|(uint32_t(uint16_t((native>>16)+c.yaw))<<16);
  const double val=item->axis==0 ? c.draw.shown.p.x : c.draw.shown.p.z;
  return AsWord(float(val));
}

void CModel2::ObserveSgt24hDecode(uint32_t address)
{
  using namespace Sgt24h;
  // Full decoder g0 = authoritative cabinet record, g1 = full slot,
  // g2 = actor base at the final store. RIP identifies the native caller.
  const unsigned slot=m_i960.GetReg(17);
  if (slot>=Cabinets) {m_sgt24hDecoded={};return;}
  m_sgt24hDecoded[slot]={};
  if (m_i960.GetReg(2)!=0xba97c) return;
  const uint32_t actor=m_i960.GetReg(18);
  if (actor<CarActorBase || (actor-CarActorBase)%CarActorStride) return;
  const uint64_t end=uint64_t(actor)+CarActorStride;
  if (end>0x500000ull+m_workRAM.size() || address!=actor+0x1720) return;
  const unsigned index=(actor-CarActorBase)/CarActorStride;
  auto word=[&](uint32_t a){return Get32(m_workRAM,a-0x500000);};
  const unsigned count=m_comm.NativeRelayCount();
  const unsigned authority=word(SelectedCabinet);
  if (count<2 || count>Cabinets || slot>=count || authority>=count ||
      word(LinkCount)!=count || word(LinkDisabled)!=0 ||
      index>=word(0x510f40) || index==word(LocalActorIndex) ||
      word(actor)!=LinkedPeerActorType || word(actor+4)!=index ||
      word(actor+DecodedCabinetSlot)!=slot ||
      m_i960.GetReg(16)!=RxActors+authority*CabinetRecordStride) return;
  const unsigned own=word(Seat);
  if (own>=count || slot==own) return;
  const auto* rows=m_workRAM.data()+RxActors-0x500000;
  const unsigned group=rows[authority*CabinetRecordStride+3];
  const unsigned state=rows[slot*CabinetRecordStride+2];
  if ((state!=3 && state!=4) || rows[slot*CabinetRecordStride+3]!=group) return;
  // Reconstruct fresh matches for the actor prefix. Never certify native r6
  // retention after an exhausted scan as newly established actor ownership.
  unsigned cursor=0,matched=Cabinets;
  for(unsigned i=0;i<=index;++i)
  {
    const unsigned type=word(CarActorBase+i*CarActorStride);
    if(type==CompactActorType) continue;
    if(type!=LocalActorType && type!=LinkedPeerActorType) return;
    while(cursor<count && !((rows[cursor*CabinetRecordStride+2]==3 ||
                            rows[cursor*CabinetRecordStride+2]==4) &&
                            rows[cursor*CabinetRecordStride+3]==group)) ++cursor;
    if(cursor==count) return;
    matched=cursor++;
  }
  if(matched!=slot) return;
  // Require the matching authority row to have been copied from this applied
  // generation. Age limits and scene validation belong to a future consumer.
  const auto token=m_comm.Sgt24hCopyToken(authority,IndyAuditUs(),UINT64_MAX);
  if (!token.generation) return;
  // Prevent two live slot entries referring to the same actor.
  for(auto& binding:m_sgt24hDecoded) if(binding.actor==actor) binding={};
  auto& binding=m_sgt24hDecoded[slot];
  binding.actor=actor;binding.authority=authority;binding.slot=slot;
  binding.phase=word(0x510948);binding.group=group;
  binding.decodedFrame=m_frameNumber;binding.applied=token;
}

uint32_t CModel2::ObserveSgt24hDraw(uint32_t address,uint32_t native)
{
  using namespace Sgt24h;
  // Geometry-only RAM path: called from other-actor dispatch at 28118.
  // Never match the direct ROM path or local camera/model dispatch.
  if (m_i960.GetReg(2)!=0x2811c) return native;
  const uint32_t body=m_i960.GetReg(16),pc=m_i960.GetPIP();
  const unsigned axis=(pc-0x21a550)/4;
  if (axis>2 || address!=body+StatePosition+4*axis || body<CarActorBase+ReceivedState) return native;
  const uint32_t actor=body-ReceivedState;
  if ((actor-CarActorBase)%CarActorStride || uint64_t(actor)+CarActorStride>0x500000ull+m_workRAM.size()) return native;
  auto word=[&](uint32_t a){return Get32(m_workRAM,a-0x500000);};
  const unsigned index=(actor-CarActorBase)/CarActorStride;
  const unsigned count=m_comm.NativeRelayCount(), authority=word(SelectedCabinet);
  // State3 is the relocated dispatch mode; no broader race-mode inference.
  if (word(0x510948)!=3 || word(0x510f14)!=1 || word(LinkDisabled)!=0 ||
      count<2 || count>Cabinets || authority>=count || word(LinkCount)!=count ||
      index>=word(0x510f40) || index==word(LocalActorIndex) || word(actor)!=LinkedPeerActorType) return native;
  const auto* rows=m_workRAM.data()+RxActors-0x500000;
  const unsigned group=rows[authority*CabinetRecordStride+3];
  for(unsigned slot=0;slot<count;++slot)
  {
    const auto& binding=m_sgt24hDecoded[slot];
    if(binding.actor!=actor) continue;
    auto& draw=m_sgt24hDraws[slot];
    const unsigned state=rows[slot*CabinetRecordStride+2];
    // Conservative observation-only ceiling, not a prediction horizon.
    const auto token=m_comm.Sgt24hCopyToken(authority,IndyAuditUs(),100000);
    if (binding.authority!=authority || binding.phase!=3 || binding.group!=group ||
        binding.slot!=slot || slot==word(Seat) || (state!=3 && state!=4) ||
        rows[slot*CabinetRecordStride+3]!=group || word(actor+DecodedCabinetSlot)!=slot ||
        !token.generation || token.epoch!=binding.applied.epoch || token.generation!=binding.applied.generation ||
        m_frameNumber<binding.decodedFrame || m_frameNumber-binding.decodedFrame>1)
    {draw={};return native;}
    // Begin one coherent triple only at the first certified load. Partial or
    // out-of-order events cannot be consumed as a complete observation.
    if(axis==0)
    {
      draw={};draw.actor=actor;draw.frame=m_frameNumber;draw.applied=token;
      for(unsigned i=0;i<3;++i)draw.nativePosition[i]=word(body+StatePosition+4*i);
      auto& udp=m_sgt24hUdp[authority];
      m_comm.LatestSgt24hPose(authority,udp);
      const auto now=IndyAuditUs();
      const auto nativeKey=Sgt24hPose::Hash(rows+authority*CabinetRecordStride,RowBytes);
      // Same authoritative row lineage is mandatory; UDP bytes never enter
      // guest state. This only makes a candidate available to future drawing.
      if(udp.received && now>=udp.received && now-udp.received<=Sgt24hPose::FreshUs &&
         udp.age<=Sgt24hPose::FreshUs-(now-udp.received) &&
         udp.packet.origin==authority && udp.packet.row[3]==group &&
         Sgt24hPose::HasNativeKey(udp.packet,nativeKey))
        draw.udpValid=ReadFullPosition(udp.packet.row.data(),udp.packet.row.size(),slot,draw.udpPosition);
      auto& history=m_sgt24hPredictionHistory[slot];
      // Frame continuity is local. Velocity uses sender timestamps only:
      // never subtract an unsynchronized sender clock from this host clock.
      if(!draw.udpValid || history.actor!=actor || history.group!=group ||
         history.localEpoch!=token.epoch || history.current.epoch!=udp.packet.epoch ||
         history.current.authority!=authority || m_frameNumber<history.lastFrame ||
         m_frameNumber-history.lastFrame>1)
        history={};
      if(draw.udpValid)
      {
        history.actor=actor;history.group=group;history.localEpoch=token.epoch;
        history.lastFrame=m_frameNumber;
        if(udp.stamp>history.current.time)
        {
          history.previous=history.current;
          history.current={draw.udpPosition,udp.stamp,udp.packet.epoch,authority,slot};
        }
        const uint64_t ahead=udp.age+(now-udp.received);
        // Limits are native-unit research settings, deliberately zero until
        // measured in an isolated run. Zero disables prediction safely.
        const double speed=m_config["Sgt24hPredictionMaxSpeed"].ValueAsDefault<double>(0);
        const double shift=m_config["Sgt24hPredictionMaxShift"].ValueAsDefault<double>(0);
        if(history.current.time==udp.stamp && UINT64_MAX-udp.stamp>=ahead)
          draw.predictedValid=Predict(history.previous,history.current,udp.stamp+ahead,
                                    100000,50000,speed,shift,draw.predictedPosition);
      }


    }
    if(draw.actor!=actor || draw.frame!=m_frameNumber || draw.applied.epoch!=token.epoch ||
       draw.applied.generation!=token.generation || draw.axes!=((1u<<axis)-1))
    {draw={};return native;}
    if(draw.nativePosition[axis]!=word(address)) {draw={};return native;}
    draw.axes|=1u<<axis;
    // Only this certified geometry-load triple may see the predicted value.
    // All simulation/camera/guest-memory reads keep their original values.
    if(draw.predictedValid && m_config["Sgt24hPrediction"].ValueAsDefault<bool>(false))
    {
      uint32_t result;
      std::memcpy(&result,&draw.predictedPosition.component[axis],sizeof(result));
      return result;
    }
    return native;
  }
  return native;
}

bool CModel2::PrepareSgt24hRelayRole()
{
  const unsigned seat=m_comm.NativeRelaySeat();
  if (!seat) return false;
  const unsigned count=m_comm.NativeRelayCount();
  if (count<1 || count>Sgt24hOnline::Cabinets || seat>count)
  {
    m_comm.FailNativeLink("invalid SGT roster");
    return false;
  }
  auto image=m_eeprom.GetImage();
  if (!Sgt24h::ConfigureRelayEeprom(image,seat-1,count))
  {
    // ROM may initialize a blank EEPROM. Comm remains closed during bootstrap.
    if (++m_sgt24hBootstrapFrames<1800) return true;
    m_comm.FailNativeLink("native SGT settings did not initialize");
    return false;
  }
  m_eeprom.SetImage(image);
  m_sgt24hRoleConfigured=true;
  if (m_sgt24hBootstrapFrames) Reset();
  m_comm.NativeRoleConfigured();
  InfoLog("Super GT 24h Online: assigned %s / CAR %u of %u (session only; experimental).",
          seat==1?"MASTER":"SLAVE",seat,count);
  return true;
}

bool CModel2::PrepareDaytonaRelayRole()
{
  const unsigned seat=m_comm.NativeRelaySeat();
  if (!seat) return false; // do not start a different saved role before Ready
  const unsigned options=m_config["NetNativeRoomOptions"]
    .ValueAsDefault<unsigned>(0);
  const unsigned carNumber=m_config["NetNativeCarNumber"]
    .ValueAsDefault<unsigned>(0);
  m_daytonaRealPlayers=m_config["NetRoomRealPlayers"]
    .ValueAsDefault<bool>(false);
  if (!NativeRoomSettings::Valid(DaytonaOnline::Game,options))
  {
    m_comm.FailNativeLink("invalid Daytona room settings");
    return false;
  }
  if (!DaytonaOnline::ConfigureRelayBackup(m_backupRAM.data(),m_backupRAM.size(),m_dpram.data(),m_dpram.size(),seat,carNumber,options))
  {
    if (++m_daytonaBootstrapFrames<1800) return true;
    m_comm.FailNativeLink("native settings backup RAM did not initialize");
    return false;
  }
  // Session-only in-memory ROM patches for Daytona 1 race-rule options.
  // m_program is the loaded main-CPU image; we patch it in memory (never the
  // on-disk ROM). The original bytes are restored when an option is off so
  // every session start re-applies the correct state.
  auto daytonaPatch32 = [&](uint32_t addr, uint32_t orig, uint32_t patched, bool on)
  {
    if (addr + 4 > m_program.size()) return;
    uint32_t v = on ? patched : orig;
    for (int i = 0; i < 4; i++)
      m_program[addr + i] = uint8_t(v >> (8 * i));
  };
  // No Pitstop: at 0xDF9C the original `ldos 0x13c(g13),r4` (3C 61 27 88)
  // gates the automatic pit entry/service transition. Replace it with
  // `b 0xe038` (9C 00 00 08) so the gate returns early and the pit-service
  // state install never runs; the lane stays open as a shortcut.
  daytonaPatch32(0xDF9C, 0x8827613C, 0x0800009C,
                 NativeRoomSettings::HasNoPitstop(DaytonaOnline::Game, options));
  // Real Players: patch the Start-request branch at offset 0x25C9C
  // (game address 0x225C9C). The original routine at 0x225C90 loads the
  // Start input, then `bbc 4,r3,0x25ca4` branches to the store at 0x225CA4
  // if Start is NOT pressed (r4 stays 0 = normal grid). If Start IS pressed,
  // r4 is set to 1 (humans-only request) before the store `st r4,0x501a80`.
  // ON (Real Players only): replace with `b 0x25ca0` so r4 is always set
  //   to 1 before the store -> request 1 -> humans-only race.
  // OFF (CPU cars on):     replace with `b 0x25ca4` so r4=1 is always
  //   skipped -> request 0 -> normal arcade grid with CPU cars.
  if (0x25C9C + 4 <= m_program.size())
  {
    const uint32_t rpWord = m_daytonaRealPlayers ? 0x08000004u : 0x08000008u;
    for (int i = 0; i < 4; i++)
      m_program[0x25C9C + i] = uint8_t(rpWord >> (8 * i));
  }
  m_daytonaRoleConfigured=true;
  if (m_daytonaBootstrapFrames)
  {
    // A cold boot of the edited backup, not a soft reset into partially
    // initialized Daytona link/work globals from the factory-default boot.
    std::fill(m_ram.begin(),m_ram.end(),0);
    std::fill(m_workRAM.begin(),m_workRAM.end(),0);
    Reset();
  }
  InfoLog("Daytona USA Online: RealPlayers=%d NoPitstop=%d.",
    m_daytonaRealPlayers,
    NativeRoomSettings::HasNoPitstop(DaytonaOnline::Game, options));
  m_comm.NativeRoleConfigured();
  InfoLog("Daytona USA Online: assigned %s / CAR NUMBER %u (session only).",seat==1?"MASTER":"SLAVE",seat);
  if (m_daytonaBootstrapFrames) InfoLog("Daytona USA Online: ROM initialized backup in %u frames.",m_daytonaBootstrapFrames);
  InfoLog("Daytona USA Online settings: %s / %s.",
    NativeRoomSettings::DifficultyName(DaytonaOnline::Game,NativeRoomSettings::Difficulty(options)),
    NativeRoomSettings::ModeName(DaytonaOnline::Game,NativeRoomSettings::Mode(options)));
  return true;
}

bool CModel2::PrepareSrallycRelayRole()
{
  const unsigned seat = m_comm.NativeRelaySeat();
  if (!seat) return false;
  const uint32_t options = m_config["NetNativeRoomOptions"].ValueAsDefault<unsigned>(0);
  auto image = m_eeprom.GetImage();
  if (!SrallycOnline::ConfigureRelayEeprom(image, seat, options))
  {
    // Let the verified ROM initialize blank/invalid serial settings. No
    // board traffic is published until its settings validate and we reboot.
    if (++m_srallycBootstrapFrames < 1800) return true;
    m_comm.FailNativeLink("native settings EEPROM did not initialize");
    return false;
  }
  m_eeprom.SetImage(image);
  m_srallycRoleConfigured = true;
  if (m_srallycBootstrapFrames) Reset();
  m_comm.NativeRoleConfigured();
  InfoLog("Sega Rally Championship Online: assigned CAR %u (session only%s).",
          seat, m_srallycBootstrapFrames ? ", initialized EEPROM" : "");
  InfoLog("Sega Rally Championship Online: room settings: Difficulty=%s, Game mode=%s.",
          NativeRoomSettings::DifficultyName(SrallycOnline::Game, NativeRoomSettings::Difficulty(options)),
          NativeRoomSettings::ModeName(SrallycOnline::Game, NativeRoomSettings::Mode(options)));
  return true;
}

void CModel2::RunFrame(void)
{
  if (m_indyLocalCollisionEnabled && !IndyLocalCollision::Active(true,m_comm.IndyOnline(),
      m_indyRoleConfigured,m_comm.OnlineSessionFailed(),IndyMotionRaceActive(),
      Get32(m_workRAM,INDY_RACE_COUNT),Get32(m_workRAM,INDY_LOCAL_ACTOR)))
  { m_indyLocalCollision.Clear(); m_indyAiLocalCollision.Clear(); }
  if (g_indyLab && std::getenv("SUPERMODEL_INDY_LAB_LIVE_HISTORY") &&
      (!m_comm.IndyOnline() || !m_indyRoleConfigured || !IndyMotionRaceActive() ||
       Get32(m_workRAM,INDY_RACE_COUNT)!=2 || Get32(m_workRAM,INDY_LOCAL_ACTOR)>=2))
    g_liveCollisionHistory.Clear();
  if (m_comm.Sgt24hOnline() && !m_sgt24hRoleConfigured && !PrepareSgt24hRelayRole()) return;
  if (m_comm.IndyOnline() && !m_indyRoleConfigured && !PrepareIndyRelayRole()) return;
  if (m_comm.SrallycOnline() && !m_srallycRoleConfigured && !PrepareSrallycRelayRole()) return;
  if (m_comm.DaytonaOnline() && !m_daytonaRoleConfigured && !PrepareDaytonaRelayRole()) return;
  if (m_srallycPrediction || m_srallycTrace) UpdateSrallycMotion();
  if (m_daytonaPrediction || m_daytonaTrace) UpdateDaytonaMotion();
  UpdateInputs();

  for (m_line = 0; m_line < TOTAL_LINES; m_line++)
  {
    if (m_line == VBLANK_LINE)
    {
      // The communication board's vblank tick (MAME's comm_tick).
      const auto race=m_comm.IndyUdpRace();
      const bool indyRace=m_comm.IndyRaceUdpEnabled() && race && Get32(m_workRAM,INDY_MODE)==5 &&
        Get32(m_workRAM,INDY_SUBMODE)==7 && race.course==Get32(m_workRAM,INDY_COURSE);
      unsigned indySlots=0;
      if (indyRace && IndyMotionRaceActive() && race.roster==IndyNativeRoster())
      {
        const unsigned players=Get32(m_workRAM,INDY_RACE_COUNT), local=Get32(m_workRAM,INDY_LOCAL_ACTOR);
        if (players>1 && local<players) indySlots=(IndyMotion::MaxActors-local+players-1)/players;
      }
      // No motion bytes are omitted before native play or for special states.
      // During the race clock a recovering seat can still confirm UDP liveness.
      if (g_fixtureComm) std::fprintf(g_fixtureComm,"X 00000000 00000001 00000000 00000000\n");
      m_comm.Tick(indyRace,indySlots);
      if (m_comm.Sgt24hOnline() && m_sgt24hRoleConfigured &&
          std::getenv("SUPERMODEL_SGT_SIM_TRACE"))
      {
        const uint64_t nowUs=IndyAuditUs();
        ++m_sgt24hVblankTicks;
        if (m_sgt24hVblankTicks%60==0 && m_sgt24hLastVblankUs)
        {
          // dt is the interval since the previous tick (one tick, not 60),
          // so the actual tick rate is 1e6/dt. Log both the per-tick rate
          // and the 60-tick aggregate rate for clarity.
          const uint64_t dt=nowUs-m_sgt24hLastVblankUs;
          InfoLog("SGT_VBLANK ticks=%llu dt_us=%llu rate=%.2f/s rate60=%.2f/s nativeFrames=%u rt=%08x",
            (unsigned long long)m_sgt24hVblankTicks,(unsigned long long)dt,
            1.0*1e6/double(dt),
            60.0*1e6/double(dt),
            Get32(m_workRAM,0x510e8c-0x500000),
            Get32(m_backupRAM,0x1d00068-0x01d00000));
        }
        m_sgt24hLastVblankUs=nowUs;
      }
      if (m_indyMotionEnabled || m_indyMotionTrace || m_indyUdpEnabled) UpdateIndyMotionFrame();
      // Debugging aid: "frame:prefix" writes texture RAM 0/1 and luma RAM to prefix_tex0.bin etc.
      if (const char *dump = getenv("SUPERMODEL_MODEL2_TEXDUMP"))
      {
        unsigned frame = 0;
        char prefix[1000] = { 0 };
        if (sscanf(dump, "%u:%999s", &frame, prefix) == 2 && frame == (unsigned) m_frameNumber)
        {
          const struct { const char *name; const void *data; size_t size; } parts[] = {
            { "tex0", m_textureRAM[0].data(), m_textureRAM[0].size() * 4 }, { "tex1", m_textureRAM[1].data(), m_textureRAM[1].size() * 4 },
            { "luma", m_lumaRAM.data(), m_lumaRAM.size() } };
          for (const auto &part : parts)
          {
            char file[1024];
            snprintf(file, sizeof(file), "%s_%s.bin", prefix, part.name);
            if (FILE *f = fopen(file, "wb"))
            {
              fwrite(part.data, 1, part.size, f);
              fclose(f);
            }
          }
        }
      }
      // Debugging aid: "frame:file" writes buffer RAM (the display list) at this vblank
      if (const char *dump = getenv("SUPERMODEL_MODEL2_BUFDUMP"))
      {
        unsigned frame = 0;
        char file[1024] = { 0 };
        if (sscanf(dump, "%u:%1023s", &frame, file) == 2 && frame == (unsigned) m_frameNumber)
          if (FILE *f = fopen(file, "wb"))
          {
            fwrite(m_bufferRAM.data(), 4, m_bufferRAM.size(), f);
            fclose(f);
          }
      }
      // The geometrizer starts a frame: in 60 Hz mode, or on even frames
      m_vblankFrame = (uint32_t) m_frameNumber;
      g_wlogFrame = (uint32_t)m_frameNumber;
      if (g_indyLab && m_frameNumber % 10 == 0) {
        std::fprintf(g_indyLab,"S %u %u %u %u %u %u %u %u %u\n",g_wlogFrame,
          Get32(m_workRAM,INDY_MODE),Get32(m_workRAM,INDY_SUBMODE),
          Get32(m_workRAM,INDY_CAR_PHASE),Get32(m_workRAM,INDY_PLAYING),
          Get32(m_workRAM,INDY_LOCAL_ACTOR),Get32(m_workRAM,INDY_RACE_COUNT),
          IndyNativeRoster(),IndyMotionRaceActive());
        for (unsigned ai=0; ai<13; ++ai) {
          const unsigned o=0x3c7a0+ai*0x1e4;
          std::fprintf(g_indyLab,"V %u %u %.6f %.6f %u %u\n",g_wlogFrame,ai,
            IndyFloat(Get32(m_workRAM,o+0x124)),IndyFloat(Get32(m_workRAM,o+0x12c)),
            Get32(m_workRAM,o+4), Get32(m_workRAM,o+0xfc));
        }
        std::fflush(g_indyLab);
      }
      if (g_wlog) {
        g_wlogFrame = (uint32_t) m_frameNumber;
        for (int ai = 0; ai < 13; ++ai) {
          uint32_t o = 0x3c7a0 + ai * 0x1e4;
          float x, z;
          std::memcpy(&x, &m_workRAM[o + 0x124], 4);
          std::memcpy(&z, &m_workRAM[o + 0x12c], 4);
          std::fprintf(g_wlog, "P %u %d %.4f %.4f\n", g_wlogFrame, ai, x, z);
        }
      }
      if ((m_videoControl & 1) == 0 || (m_vblankFrame & 1) == 0)
      {
        if (m_geoLLE)
          RunGeometrizer();
        else
          m_video3d.GeoParse(m_geoReadAddress);
      }
      if (m_intEna & 1)
      {
        m_intReq |= 1;
        IRQUpdate();
      }
    }
    RunLine();
    if (m_indyEntryAbort) return;
  }

  if (m_wheelBoard)
    m_wheelBoard->RunFrame();
  if (m_billBoard)
    m_billBoard->RunFrame();

  if (m_indyEntryWaiting)
  {
    if (Get32(m_workRAM,INDY_MODE) != 5 || Get32(m_workRAM,INDY_SUBMODE) != 6 || Get32(m_workRAM,INDY_FLAG_PHASE) != 2)
    {
      m_comm.FailIndyEntry("guest left the flag screen without release");
      return;
    }
    // Keep the last fully rendered native flag scene visible (the ROM's
    // animation has already reached its last frame).
  }
  else if (m_daytonaEntryWaiting)
  {
    if (Get32(m_workRAM,DAYTONA_CHOOSE_STATE) != 0x00080000)
    {
      // The guest left the transmission-choose checkpoint without holding
      // Start. Treat this as a graceful opt-out: release the barrier and
      // let the ROM proceed with its own choice. No abort.
      m_daytonaEntryWaiting = false;
      m_comm.GateDaytonaEntry(DaytonaNativeRoster(), m_frameNumber);
    }
    // Keep the last fully rendered transmission-choose scene visible.
  }
  else BuildVideoFrame();
  ++m_frameNumber;

  if (m_logIO && (m_frameNumber % 60) == 0)
    DebugLog("Model 2 frame %llu: i960 IP=%08X%s%s copro PC=%05X%s%s FIFO in=%u out=%u IRQ req=%03X ena=%03X video=%X geo read=%05X write=%05X\n",
      (unsigned long long) m_frameNumber, m_i960.GetIP(), m_halted[CPU_I960] ? " (halted)" : "", m_i960.IsFatalHalted() ? " (FATAL)" : "",
      m_model2c ? (unsigned) m_tgpx4.GetPC() : m_model2b ? (unsigned) m_sharc.GetPC() : (unsigned) m_tgp.GetPC(), m_halted[CPU_COPRO] ? " (halted)" : "", m_coproHeld ? " (held)" : "",
      (unsigned) m_fifoIn.values.size(), (unsigned) m_fifoOut.values.size(), m_intReq, m_intEna, m_videoControl, m_geoReadAddress, m_geoWriteAddress);

  if (m_soundBoard)
    m_soundBoard->RunFrame();
  if (m_m1SoundBoard && !m_m1SoundMixer)
    m_m1SoundBoard->RunFrame();     // (mixed in by the SCSP board otherwise)

  // Debugging aid: "frame:file" writes that frame to a BMP file
  if (const char *dump = getenv("SUPERMODEL_MODEL2_DUMP"))
  {
    unsigned frame = 0;
    char file[1024] = { 0 };
    if (m_render && sscanf(dump, "%u:%1023s", &frame, file) == 2 && frame == (unsigned) m_frameNumber)
      m_render->RequestDump(file);
  }
  // Debugging aid: "n:prefix" writes every n-th frame to prefix_<frame>.bmp
  if (const char *every = getenv("SUPERMODEL_MODEL2_DUMP_EVERY"))
  {
    unsigned n = 0;
    char prefix[1000] = { 0 };
    if (m_render && sscanf(every, "%u:%999s", &n, prefix) == 2 && n && (m_frameNumber % n) == 0)
    {
      char file[1024];
      snprintf(file, sizeof(file), "%s_%05u.bmp", prefix, (unsigned) m_frameNumber);
      m_render->RequestDump(file);
    }
  }

  if (m_render && m_indyEntryDump)
  {
    const uint64_t nativeFrame = m_frameNumber-1;
    const char* stage = nullptr;
    unsigned race = m_indyRace;
    if (m_indyEntryWaiting && nativeFrame == m_indyHeldFrame+8) { stage = "flag"; ++race; }
    else if (m_indyIntroShot && nativeFrame == m_indyIntroShot) { stage = "intro"; m_indyIntroShot = 0; }
    else if (m_indyRaceShot && nativeFrame == m_indyRaceShot) { stage = "race"; m_indyRaceShot = 0; }
    if (stage) m_render->RequestDump("indy-" + std::string(stage) + "-" + std::to_string(race) + ".bmp");
  }
  RenderFrame();
  AuditIndyEntryFrame();
}

void CModel2::RenderFrame(void)
{
  if (BeginFrameVideo() && m_render)
  {
    m_render->DrawFrame(m_video);
    if (m_superAA)
      m_superAA->Draw();
  }
  EndFrameVideo();
}

// Diagnostic PC histogram (SUPERMODEL_I960_PCHIT=<file>): written on SIGTERM.
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <vector>
namespace I960PcHit {
  static std::vector<uint32_t> hits(0x1000000 / 4, 0);
  static const char* path = nullptr;
  static void Dump() {
    if (!path) return;
    FILE* f = std::fopen(path, "w");
    if (!f) return;
    for (size_t i = 0; i < hits.size(); ++i)
      if (hits[i]) std::fprintf(f, "%06zx %u\n", i * 4, hits[i]);
    std::fclose(f);
  }
  static void OnSignal(int sig) { Dump(); std::signal(sig, SIG_DFL); std::raise(sig); }
  static std::vector<uint8_t>* ram = nullptr;
  static int snapN = 0;
  static const char* snapBase = nullptr;
  [[maybe_unused]] static void Snapshot(int) {
    if (!snapBase || !ram) return;
    char name[512];
    std::snprintf(name, sizeof name, "%s_%04d.pc", snapBase, snapN);
    FILE* f = std::fopen(name, "w");
    if (f) {
      for (size_t i = 0; i < hits.size(); ++i)
        if (hits[i]) std::fprintf(f, "%06zx %u\n", i * 4, hits[i]);
      std::fclose(f);
    }
    std::snprintf(name, sizeof name, "%s_%04d.ram", snapBase, snapN);
    f = std::fopen(name, "wb");
    if (f) {
      // actor table (0x3c000-0x3e000) and the flag area (0x44000-0x44800), work RAM offsets
      if (ram->size() >= 0x44800) {
        std::fwrite(ram->data() + 0x3c000, 1, 0x2000, f);
        std::fwrite(ram->data() + 0x44000, 1, 0x800, f);
      }
      std::fclose(f);
    }
    ++snapN;
  }
  // Replay fixture only; file contents include copyrighted guest program and
  // guest RAM. Keep local and do not check captured files into the repository.
  static int fixtureN=0;
  static bool fixtureWaiting=false;
  static uint32_t fixtureReturn=0, fixtureOuterReturn=0;
  static uint64_t fixtureLast=0, fixtureOuterFrame=0;
  static uint64_t fixtureStartFrame=0, fixtureLastAttempt=0;
  static uint32_t fixtureDetectorReturn=0, fixtureCandidate=0;
  static unsigned fixtureActor=0;
  static bool fixturePeerSeen=false, fixtureFlagSeen=false, fixtureReturned=false;
  static bool fixturePhysicsRead=false, fixturePhysicsCall=false, fixtureX=false, fixtureZ=false;
  static bool fixtureProgramSaved=false;
  static std::function<void(CBlockFile*)> fixtureSaveDevices;
  static void SaveFixture(const std::string &file, CI960 &cpu,
                          std::vector<uint8_t> &work, std::vector<uint8_t> &main,
                          uint64_t frame, unsigned actor, const IndyLocalCollisionLab::Sample &pose) {
    CBlockFile b;
    if (Result::OKAY!=b.Create(file,"Indy collision fixture","lab data; do not distribute")) return;
    b.NewBlock("Fixture metadata", "v1");
    uint32_t version=1, returnPC=fixtureReturn, valid=pose.valid, reset=pose.reset;
    b.Write(version); b.Write(frame); b.Write(actor); b.Write(returnPC);
    b.Write(valid); b.Write(reset); b.Write(pose.now.x); b.Write(pose.now.z);
    b.Write(pose.previous.x); b.Write(pose.previous.z);
    b.NewBlock("Fixture main RAM", "");
    uint32_t size=main.size(); b.Write(size); b.Write(main.data(),size);
    b.NewBlock("Fixture work RAM", "");
    size=work.size(); b.Write(size); b.Write(work.data(),size);
    cpu.SaveState(&b,"Fixture i960");
    if (std::getenv("SUPERMODEL_INDY_LAB_SHARC_FIXTURE") && fixtureSaveDevices) fixtureSaveDevices(&b);
    b.Close();
  }
  static void Install(CI960& cpu, std::vector<uint8_t>& workRAM, std::vector<uint8_t>& mainRAM,
                      std::vector<uint8_t>& program, uint64_t &frameNumber,
                      std::function<void(CBlockFile*)> saveDevices) {
    fixtureSaveDevices=std::move(saveDevices);
    ram = &workRAM;
    if (const char* lp = std::getenv("SUPERMODEL_INDY_LAB_STATE")) g_indyLab = std::fopen(lp, "w");
    if (const char* wp = std::getenv("SUPERMODEL_I960_WLOG")) g_wlog = std::fopen(wp, "w");
    snapBase = std::getenv("SUPERMODEL_I960_SNAP");
#if defined(SIGUSR1)
    if (snapBase) std::signal(SIGUSR1, Snapshot);
#endif

    if (const char* breakpoint = std::getenv("SUPERMODEL_I960_BREAKPOINT")) {
      char* end = nullptr;
      const unsigned long address = std::strtoul(breakpoint, &end, 0);
      if (end != breakpoint && *end == '\0' && address <= 0xfffffffful) {
        const char* report = std::getenv("SUPERMODEL_I960_BREAKPOINT_LOG");
        cpu.SetDebugBreakpoint(static_cast<uint32_t>(address),
          [&cpu, &workRAM, &frameNumber, address, report]() {
            FILE* out = report ? std::fopen(report, "w") : stderr;
            if (!out) out = stderr;
            unsigned length = 0;
            const std::string instruction = cpu.Disassemble(static_cast<uint32_t>(address), &length);
            std::fprintf(out, "I960_BREAK frame=%llu pc=%08lx length=%u instruction=%s\n",
                         (unsigned long long)frameNumber, address, length, instruction.c_str());
            for (unsigned r = 0; r < 32; ++r)
              std::fprintf(out, "r%02u=%08x%s", r, cpu.GetReg(r), (r % 4 == 3) ? "\n" : " ");
            std::fprintf(out, "WORK_RAM[0x3c200..0x3c2fc]\n");
            for (unsigned off = 0x3c200; off <= 0x3c2fc && off + 4 <= workRAM.size(); off += 4)
              std::fprintf(out, "%05x:%08x%s", off, Get32(workRAM, off), ((off - 0x3c200) % 16 == 12) ? "\n" : " ");
            auto dumpRAM = [&](uint32_t address, const char* label, unsigned bytes) {
              std::fprintf(out, "RAM %s at %08x\n", label, address);
              const uint32_t first = address > bytes / 2 ? (address - bytes / 2) & ~3u : address & ~3u;
              const uint32_t last = address + bytes / 2;
              for (uint32_t a = first; a <= last; a += 4) {
                if (a < 0x500000 || a - 0x500000 + 4 > workRAM.size()) continue;
                std::fprintf(out, "%08x:%08x%s", a, Get32(workRAM, a - 0x500000),
                             ((a - first) % 16 == 12) ? "\n" : " ");
              }
              std::fputc('\n', out);
            };
            dumpRAM(cpu.GetReg(17), "g17 object", 0x100);
            dumpRAM(0x005ec6b0, "network timeout counter", 0x40);
            dumpRAM(0x0053c320, "Indy board status", 0x40);
            dumpRAM(cpu.GetReg(29), "r29 stack/frame", 0x100);
            std::fflush(out);
            if (report && out != stderr) std::fclose(out);
          });
      }
    }

    path = std::getenv("SUPERMODEL_I960_PCHIT");
    if (!path) return;
    std::signal(SIGTERM, OnSignal);
    std::signal(SIGINT, OnSignal);
    cpu.SetTraceCallback([&cpu,&workRAM,&mainRAM,&program,&frameNumber](uint32_t ip) {
      g_wlogIP = ip; if (ip < 0x1000000) hits[ip >> 2]++;
      const char *base=std::getenv("SUPERMODEL_INDY_LAB_FIXTURE");
      if (!base || !g_indyLab || !std::getenv("SUPERMODEL_INDY_LAB_LIVE_HISTORY") ||
          std::getenv("SUPERMODEL_INDY_LAB_LOCAL_POSE") || std::getenv("SUPERMODEL_INDY_LAB_COLLISION_READS")) return;
      const bool peerOnly=std::getenv("SUPERMODEL_INDY_LAB_FIXTURE_PEER")!=nullptr;
      const bool response=std::getenv("SUPERMODEL_INDY_LAB_FIXTURE_RESPONSE")!=nullptr;
      const bool requirePeer=response || std::getenv("SUPERMODEL_INDY_LAB_FIXTURE_REQUIRE_PEER")!=nullptr;
      if (peerOnly && requirePeer) return; // distinct entry semantics; do not mix modes
      auto discard=[&](const char *why) {
        if (g_fixtureIO) { std::fclose(g_fixtureIO); g_fixtureIO=nullptr; }
        if (g_fixtureComm) { std::fclose(g_fixtureComm); g_fixtureComm=nullptr; }
        std::remove((std::string(base)+std::to_string(fixtureN)+".in").c_str());
        std::remove((std::string(base)+std::to_string(fixtureN)+".io").c_str());
        std::remove((std::string(base)+std::to_string(fixtureN)+".comm").c_str());
        std::fprintf(g_indyLab,"FIXTURE_REJECT %d %llu %s\n",fixtureN,(unsigned long long)frameNumber,why);
        std::fflush(g_indyLab); fixtureWaiting=false;
      };
      if (fixtureWaiting && requirePeer) {
        if (frameNumber!=fixtureStartFrame) { discard("frame_changed"); return; }
        if (ip==0xac264 && cpu.GetReg(16)==0x53c7a0+(1-fixtureActor)*0x1e4) {
          fixturePeerSeen=true; fixtureCandidate=cpu.GetReg(16);
          std::fprintf(g_indyLab,"FIXTURE_PEER %d %llu %u %08x\n",fixtureN,(unsigned long long)frameNumber,fixtureActor,fixtureCandidate);
          std::fflush(g_indyLab);
        }
        if (ip==0xac340 && fixturePeerSeen && Get32(workRAM,0x440b0)==1) fixtureFlagSeen=true;
        if (ip==fixtureDetectorReturn) {
          if (!fixturePeerSeen || !fixtureFlagSeen || Get32(workRAM,0x440b0)!=1) { discard("no_selected_peer_flag"); return; }
          fixtureReturned=true;
          std::fprintf(g_indyLab,"FIXTURE_DETECTOR_RETURN %d %llu %06x\n",fixtureN,(unsigned long long)frameNumber,ip);
          std::fflush(g_indyLab);
        }
        if (response && fixtureReturned) {
          // Refuse to attribute a later flag to this detector if a second
          // detector call occurs first, even within the same frame.
          if (ip==0xac230) { discard("detector_reentered"); return; }
          if (ip==0x21dc8) {
            if (Get32(workRAM,0x440b0)!=1) { discard("flag_changed"); return; }
            fixturePhysicsRead=true;
          }
          if (ip==0x21e28 && fixturePhysicsRead) fixturePhysicsCall=true;
          if (ip==0x20ec4 && fixturePhysicsCall) fixtureX=true;
          if (ip==0x20ed0 && fixtureX) fixtureZ=true;
        }
      }
      if (fixtureWaiting && ip==fixtureReturn) {
        if (requirePeer && (!fixturePeerSeen || !fixtureFlagSeen || !fixtureReturned ||
            (response && (!fixturePhysicsRead || !fixturePhysicsCall || !fixtureX || !fixtureZ)))) {
          discard("incomplete_peer_response_path"); return;
        }
        if (g_fixtureIO) { std::fclose(g_fixtureIO); g_fixtureIO=nullptr; }
        if (g_fixtureComm) {
          std::fprintf(g_fixtureComm,"E 00000002 00000000 00000000 00000000\n");
          std::fclose(g_fixtureComm); g_fixtureComm=nullptr;
        }
        const IndyLocalCollisionLab::Sample unused{};
        SaveFixture(std::string(base)+std::to_string(fixtureN)+".out",cpu,workRAM,mainRAM,frameNumber,0,unused);
        if (response) std::fprintf(g_indyLab,"FIXTURE_RESPONSE %d %llu candidate=%08x path=21dc8,21e28,20ec4,20ed0\n",fixtureN,(unsigned long long)frameNumber,fixtureCandidate);
        std::fprintf(g_indyLab,"FIXTURE_END %d %llu %06x\n",fixtureN,(unsigned long long)frameNumber,ip);
        std::fflush(g_indyLab); fixtureWaiting=false; ++fixtureN;
      }
      if (ip==0xac230) { fixtureOuterReturn=cpu.GetReg(CI960::REG_RIP); fixtureOuterFrame=frameNumber; }
      if (peerOnly && (frameNumber<fixtureOuterFrame || frameNumber-fixtureOuterFrame>1)) return;
      if (ip!=(peerOnly?0xac264:0xac230) || fixtureWaiting || fixtureN>=(requirePeer?1:4) ||
          (fixtureN && frameNumber-fixtureLast<20) || (requirePeer && fixtureLastAttempt==frameNumber) ||
          Get32(workRAM,INDY_MODE)!=5 || Get32(workRAM,INDY_SUBMODE)!=7 ||
          Get32(workRAM,INDY_CAR_PHASE)!=4 || Get32(workRAM,INDY_PLAYING)!=1 ||
          Get32(workRAM,INDY_RACE_COUNT)!=2) return;
      const unsigned actor=Get32(workRAM,INDY_LOCAL_ACTOR);
      if (actor>=2) return;
      if (peerOnly && cpu.GetReg(16)!=0x53c7a0+(1-actor)*0x1e4) return;
      const unsigned own=0x3c7a0+actor*0x1e4, peer=0x3c7a0+(1-actor)*0x1e4;
      const IndyLocalCollisionLab::Vec now{IndyFloat(Get32(workRAM,own+0x0c)),IndyFloat(Get32(workRAM,own+0x14))};
      const float dx=now.x-IndyFloat(Get32(workRAM,peer+0x124)), dz=now.z-IndyFloat(Get32(workRAM,peer+0x12c));
      if (!peerOnly && dx*dx+dz*dz>144) return; // proximity selects a fixture, not proof of contact
      fixtureDetectorReturn=peerOnly ? fixtureOuterReturn : cpu.GetReg(CI960::REG_RIP);
      if (!fixtureDetectorReturn || fixtureDetectorReturn>=0x200000 || fixtureDetectorReturn==0xac264) return;
      fixtureReturn=response ? 0x20ed8 : fixtureDetectorReturn;
      auto shadow=g_liveCollisionHistory;
      const auto pose=shadow.Step(frameNumber,actor,now);
      if (!pose.valid) return;
      if (!fixtureProgramSaved) {
        FILE* f=std::fopen((std::string(base)+"program.bin").c_str(),"wb");
        if (!f) return;
        const auto bytes=std::fwrite(program.data(),1,program.size(),f); std::fclose(f);
        if (bytes!=program.size()) return;
        fixtureProgramSaved=true;
      }
      fixtureActor=actor; fixtureStartFrame=frameNumber; fixtureLastAttempt=frameNumber;
      fixturePeerSeen=fixtureFlagSeen=fixtureReturned=false;
      fixturePhysicsRead=fixturePhysicsCall=fixtureX=fixtureZ=false; fixtureCandidate=0;
      SaveFixture(std::string(base)+std::to_string(fixtureN)+".in",cpu,workRAM,mainRAM,frameNumber,actor,pose);
      g_fixtureIO=std::fopen((std::string(base)+std::to_string(fixtureN)+".io").c_str(),"w");
      if (!g_fixtureIO) { std::fprintf(g_indyLab,"FIXTURE_IO_OPEN_FAILED\n"); std::fflush(g_indyLab); return; }
      if (std::getenv("SUPERMODEL_INDY_LAB_COMM_FIXTURE")) {
        g_fixtureComm=std::fopen((std::string(base)+std::to_string(fixtureN)+".comm").c_str(),"w");
        if (!g_fixtureComm) {
          std::fclose(g_fixtureIO); g_fixtureIO=nullptr;
          std::remove((std::string(base)+std::to_string(fixtureN)+".in").c_str());
          std::remove((std::string(base)+std::to_string(fixtureN)+".io").c_str());
          std::fprintf(g_indyLab,"FIXTURE_COMM_OPEN_FAILED\n"); std::fflush(g_indyLab); return;
        }
        std::fprintf(g_fixtureComm,"B 00000002 00000000 00000000 00000000\n");
      }
      std::fprintf(g_indyLab,"FIXTURE_BEGIN %d %llu %u %06x %.6f\n",fixtureN,(unsigned long long)frameNumber,actor,fixtureReturn,std::sqrt(dx*dx+dz*dz));
      std::fflush(g_indyLab); fixtureWaiting=true; fixtureLast=frameNumber;
    });
  }
}

void CModel2::Reset(void)
{
  g_indyScriptRunning=false; // lab input timeline cannot survive reset/load
  m_sgt24hDecoded={};
  m_sgt24hDraws={};
  m_sgt24hUdp={};
  m_sgt24hPredictionHistory={};
  ClearIndyMotion();
  ClearSrallycMotion();
  ClearDaytonaMotion();
  m_indyEntryAbort = m_indyEntryWaiting = false;
  m_indyAuditIntro = m_indyAuditTrack = m_indyAuditGo = m_indyAuditReturn = false;
  m_indyHeldFrame = m_indyIntroShot = m_indyRaceShot = 0;
  if (m_extra == Extra::Crypt5881)
    m_crypt5881.Reset();
  if (m_extra == Extra::Comp0229)
    m_comp0229.Reset();
  m_cryptFirstRead = true;
  m_doaDummy = m_doaStatus = false;
  m_maxxState = m_gtxState = 0;
  m_intReq = 0;
  m_intEna = 0;
  m_coproCtl = 0;
  m_coproCount = 0;
  m_geoCtl = 0;
  m_geoCount = 0;
  m_ctrlMode = 0;
  for (int i = 0; i < 4; i++)
  {
    m_timerVal[i] = 0xfffff;
    m_timerOrig[i] = 0;
    m_timerRun[i] = false;
  }
  m_uart.Reset();
  m_uart.WriteCTS(0);
  m_io = IOChip();
  m_eeprom.Reset();
  {
    DriveBoard board;
    board.present = m_driveBoard.present;
    board.ski = m_driveBoard.ski;
    m_driveBoard = board;
  }

  // MAME: "initialize bufferram to a sane default"
  std::fill(m_bufferRAM.begin(), m_bufferRAM.end(), 0x07800f0f);

  m_fifoIn.values.clear();
  m_fifoIn.extra.clear();
  m_fifoOut.values.clear();
  m_fifoOut.extra.clear();
  for (int i = 0; i < 2; i++)
  {
    m_halted[i] = false;
    m_emptyTriggered[i] = false;
    m_fullTriggered[i] = false;
    m_time[i] = 0;
  }
  m_geoWriteAddress = 0;
  m_geoReadAddress = 0;
  m_coproBank = 0;
  m_coproSinCosBase = m_coproInvBase = m_coproISqrtBase = 0;
  std::fill(std::begin(m_coproAtanBase), std::end(m_coproAtanBase), 0);
  m_coproHeld = true;   // until there's a program
  m_geoProgram.clear();
  m_lineEnd = 0;
  m_uartClockFrac = 0;

  m_i960.Reset();
  I960PcHit::Install(m_i960, m_workRAM, m_ram, m_program, m_frameNumber, [this](CBlockFile *b) {
    // Capture a quiescent SHARC plus FIFO/scheduler state while i960 is paused
    // at an instruction boundary. No extra ROMs are stored in this block.
    m_sharc.SaveState(b,"Fixture SHARC");
    b->NewBlock("Fixture devices", "v1");
    uint32_t version=1, count=0;
    b->Write(version);
    const int64_t i960Now=I960Now(); b->Write(i960Now); b->Write(m_time[CPU_COPRO]); b->Write(m_lineEnd);
    b->Write(m_halted); b->Write(m_emptyTriggered); b->Write(m_fullTriggered); b->Write(m_coproHeld); b->Write(m_coproCtl);
    auto fifo=[&](const CFIFO &f) {
      uint32_t limit=uint32_t(f.size); b->Write(limit);
      count=uint32_t(f.values.size()); b->Write(count); for (uint32_t x:f.values) b->Write(x);
      count=uint32_t(f.extra.size()); b->Write(count); for (uint32_t x:f.extra) b->Write(x);
    };
    fifo(m_fifoIn); fifo(m_fifoOut);
    count=uint32_t(m_bufferRAM.size()); b->Write(count); b->Write(m_bufferRAM.data(),count*4);
    // Extra timing inputs for a future validated scheduler replay. These do
    // not make the asynchronous replayer scheduler-faithful by themselves.
    b->NewBlock("Fixture timing", "v2");
    uint32_t versionTiming=2; b->Write(versionTiming);
    count=uint32_t(m_waitStateRAM.size()); b->Write(count); b->Write(m_waitStateRAM.data(),count);
    b->Write(m_timerVal); b->Write(m_timerOrig); b->Write(m_timerRun); b->Write(m_timerStart);
    b->Write(m_intReq); b->Write(m_intEna); b->Write(m_line); b->Write(m_uartClockFrac);
    const int elapsed=m_i960.CyclesRun(); b->Write(elapsed);
    // Snapshot happens inside Run(), not at the start of a new time slice.
    // Its original remaining budget is needed to reproduce the next switch.
    b->Write(g_fixtureSliceStart); b->Write(g_fixtureSliceBudget);
    const bool inI960 = m_running==CPU_I960;
    const bool delayed = m_i960.HasDelayedCallback();
    b->Write(inI960); b->Write(delayed);
    // UART can advance at each completed scan line and may raise an IRQ.
    m_uart.SaveState(b, "Fixture UART");
    if (std::getenv("SUPERMODEL_INDY_LAB_COMM_FIXTURE")) {
      // Raw comm board save plus the effective guest-visible view. SaveState
      // alone omits the Indy UDP guest overlay. Private lab data only.
      m_comm.SaveState(b);
      b->NewBlock("Fixture comm view", "v1");
      uint32_t commVersion=2, commSize=0x4000;
      b->Write(commVersion); b->Write(commSize);
      std::vector<uint8_t> view(commSize);
      for (unsigned i=0;i<commSize;++i) view[i]=m_comm.ReadShared(i);
      b->Write(view.data(),commSize);
    }
  });
  m_tgp.Reset();
  m_tgpx4.Reset();          // held (m_coproHeld) until the i960 boots it
  if (m_model2b)
  {
    // MAME: halted, FIFO in empty, FIFO out not full
    m_sharc.Reset();
    m_sharc.SetHalt(true);
    UpdateSHARCFlags();
    m_geoSharc.Reset();
    m_geoSharc.SetHalt(true);
    std::fill(m_geoPolyRAM.begin(), m_geoPolyRAM.end(), 0);
    m_geoROMAddress = 0;
  }
  m_tiles.Reset();
  m_video3d.Reset();
  if (m_soundBoard)
    m_soundBoard->Reset();
  if (m_m1SoundBoard)
    m_m1SoundBoard->Reset();
  m_ioBoardBootFrames = IO_BOARD_BOOT_FRAMES;
  m_gearSel = 0;
  if (g_fixtureComm) std::fprintf(g_fixtureComm,"X 00000000 00000002 00000000 00000000\n");
  m_comm.Reset();
  if (m_wheelBoard)
    m_wheelBoard->Reset();
  if (m_billBoard)
    m_billBoard->Reset();
  IRQUpdate();

  DebugLog("Model 2 reset\n");
}


/******************************************************************************
 Save states and NVRAM
******************************************************************************/

void CModel2::SaveState(CBlockFile *SaveState)
{
  m_i960.FlushDelayed();   // (a sound interrupt check due within two cycles)
  SaveState->NewBlock("Model 2", __FILE__);
  WriteVector(SaveState, m_ram);
  WriteVector(SaveState, m_workRAM);
  WriteVector(SaveState, m_bufferRAM);
  WriteVector(SaveState, m_backupRAM);
  WriteVector(SaveState, m_paletteRAM);
  WriteVector(SaveState, m_colorXlat);
  WriteVector(SaveState, m_textureRAM[0]);
  WriteVector(SaveState, m_textureRAM[1]);
  WriteVector(SaveState, m_lumaRAM);
  WriteVector(SaveState, m_fbVRAM[0]);
  WriteVector(SaveState, m_fbVRAM[1]);
  WriteVector(SaveState, m_waitStateRAM);
  WriteVector(SaveState, m_tgpProgram);
  WriteVector(SaveState, m_dpram);

  auto saveFIFO = [&](const CFIFO &f)
  {
    uint32_t n = (uint32_t) f.values.size(), e = (uint32_t) f.extra.size();
    SaveState->Write(n);
    for (uint32_t v : f.values)
      SaveState->Write(v);
    SaveState->Write(e);
    for (uint32_t v : f.extra)
      SaveState->Write(v);
  };
  saveFIFO(m_fifoIn);
  saveFIFO(m_fifoOut);
  SaveState->Write(m_halted);
  SaveState->Write(m_emptyTriggered);
  SaveState->Write(m_fullTriggered);
  SaveState->Write(m_coproHeld);
  SaveState->Write(m_coproCtl);
  SaveState->Write(m_coproCount);
  SaveState->Write(m_coproBank);
  SaveState->Write(m_coproSinCosBase);
  SaveState->Write(m_coproInvBase);
  SaveState->Write(m_coproISqrtBase);
  SaveState->Write(m_coproAtanBase);
  SaveState->Write(m_geoCtl);
  SaveState->Write(m_geoCount);
  SaveState->Write(m_geoWriteAddress);
  SaveState->Write(m_geoReadAddress);
  SaveState->Write(m_videoControl);
  SaveState->Write(m_vblankFrame);
  SaveState->Write(m_renderTestMode);
  SaveState->Write(m_renderMode);
  SaveState->Write(m_renderUnk);
  SaveState->Write(m_intReq);
  SaveState->Write(m_intEna);
  SaveState->Write(m_timerVal);
  SaveState->Write(m_timerOrig);
  SaveState->Write(m_timerRun);
  SaveState->Write(m_timerStart);
  SaveState->Write(m_io);
  SaveState->Write(m_ctrlMode);
  SaveState->Write(m_time);
  SaveState->Write(m_lineEnd);
  SaveState->Write(m_uartClockFrac);
  SaveState->Write(m_frameNumber);
  SaveState->Write(m_gearSel);
  SaveState->Write(m_lightgunMux);

  m_i960.SaveState(SaveState, "Model 2 i960");
  m_tgp.SaveState(SaveState, "Model 2 TGP");
  if (m_model2c)
    m_tgpx4.SaveState(SaveState, "Model 2 TGPx4");
  if (m_model2b)
  {
    m_sharc.SaveState(SaveState, "Model 2 SHARC");
    m_geoSharc.SaveState(SaveState, "Model 2 geometrizer SHARC");
    SaveState->NewBlock("Model 2 geometrizer", __FILE__);
    WriteVector(SaveState, m_geoPolyRAM);
    SaveState->Write(m_geoROMAddress);
    // Which geometrizer made the state: the program's SHARC state only exists
    // with the low level one, so the two can't load each other's states
    SaveState->NewBlock("Model 2 geometrizer mode", __FILE__);
    SaveState->Write(uint8_t(m_geoLLE ? 1 : 0));
  }
  m_tiles.SaveState(SaveState);
  m_video3d.SaveState(SaveState);
  m_uart.SaveState(SaveState, "Model 2 UART");
  m_comm.SaveState(SaveState);
  m_eeprom.SaveState(SaveState);
  if (m_extra != Extra::None)
  {
    SaveState->NewBlock("Model 2 protection", __FILE__);
    WriteVector(SaveState, m_protRAM);
    SaveState->Write(m_cryptFirstRead);
    SaveState->Write(m_doaDummy);
    SaveState->Write(m_doaStatus);
    SaveState->Write(m_maxxState);
    SaveState->Write(m_gtxState);
    if (m_extra == Extra::Crypt5881)
      m_crypt5881.SaveState(SaveState);
    if (m_extra == Extra::Comp0229)
      m_comp0229.SaveState(SaveState, "Model 2 317-0229");
  }
  if (m_soundBoard)
    m_soundBoard->SaveState(SaveState);
  if (m_m1SoundBoard)
    m_m1SoundBoard->SaveState(SaveState);
  if (m_driveBoard.present)
  {
    SaveState->NewBlock("Model 2 drive board", __FILE__);
    SaveState->Write(m_driveBoard.initialized);
    SaveState->Write(m_driveBoard.initCommands);
    SaveState->Write(m_driveBoard.readMode);
  }
  if (m_wheelBoard)
    m_wheelBoard->SaveState(SaveState);
  if (m_billBoard)
    m_billBoard->SaveState(SaveState);
}

void CModel2::LoadState(CBlockFile *SaveState)
{
  g_indyScriptRunning=false; // lab input timeline cannot survive reset/load
  m_sgt24hDecoded={};
  m_sgt24hDraws={};
  m_sgt24hUdp={};
  m_sgt24hPredictionHistory={};
  ClearIndyMotion();
  ClearSrallycMotion();
  ClearDaytonaMotion();
  // 2B: the state must come from the same geometrizer (low level or
  // simulation); states without the block were made by the simulation
  if (m_model2b)
  {
    uint8_t lle = 0;
    if (Result::OKAY == SaveState->FindBlock("Model 2 geometrizer mode"))
      SaveState->Read(lle);
    if ((lle != 0) != m_geoLLE)
    {
      ErrorLog("Unable to load Model 2 state: it was saved with the %s geometrizer, but the %s geometrizer is running "
        "(HighLevelGeometrizer=%d). Set HighLevelGeometrizer=%d to load it.",
        lle ? "low level" : "simulated", m_geoLLE ? "low level" : "simulated", m_geoLLE ? 0 : 1, lle ? 0 : 1);
      return;
    }
  }
  if (Result::OKAY != SaveState->FindBlock("Model 2"))
  {
    ErrorLog("Unable to load Model 2 state. Save state file is corrupt.");
    return;
  }
  ReadVector(SaveState, m_ram);
  ReadVector(SaveState, m_workRAM);
  ReadVector(SaveState, m_bufferRAM);
  ReadVector(SaveState, m_backupRAM);
  ReadVector(SaveState, m_paletteRAM);
  ReadVector(SaveState, m_colorXlat);
  ReadVector(SaveState, m_textureRAM[0]);
  ReadVector(SaveState, m_textureRAM[1]);
  m_textureDirty[0] = true;
  m_textureDirty[1] = true;
  ReadVector(SaveState, m_lumaRAM);
  ReadVector(SaveState, m_fbVRAM[0]);
  ReadVector(SaveState, m_fbVRAM[1]);
  ReadVector(SaveState, m_waitStateRAM);
  ReadVector(SaveState, m_tgpProgram);
  ReadVector(SaveState, m_dpram);
  m_ioBoardBootFrames = 0;

  auto loadFIFO = [&](CFIFO &f)
  {
    uint32_t n = 0, v = 0;
    f.values.clear();
    f.extra.clear();
    SaveState->Read(n);
    for (uint32_t i = 0; i < n; i++)
    {
      SaveState->Read(v);
      f.values.push_back(v);
    }
    SaveState->Read(n);
    for (uint32_t i = 0; i < n; i++)
    {
      SaveState->Read(v);
      f.extra.push_back(v);
    }
  };
  loadFIFO(m_fifoIn);
  loadFIFO(m_fifoOut);
  SaveState->Read(m_halted);
  SaveState->Read(m_emptyTriggered);
  SaveState->Read(m_fullTriggered);
  SaveState->Read(m_coproHeld);
  SaveState->Read(m_coproCtl);
  SaveState->Read(m_coproCount);
  SaveState->Read(m_coproBank);
  SaveState->Read(m_coproSinCosBase);
  SaveState->Read(m_coproInvBase);
  SaveState->Read(m_coproISqrtBase);
  SaveState->Read(m_coproAtanBase);
  SaveState->Read(m_geoCtl);
  SaveState->Read(m_geoCount);
  SaveState->Read(m_geoWriteAddress);
  SaveState->Read(m_geoReadAddress);
  SaveState->Read(m_videoControl);
  SaveState->Read(m_vblankFrame);
  SaveState->Read(m_renderTestMode);
  SaveState->Read(m_renderMode);
  SaveState->Read(m_renderUnk);
  SaveState->Read(m_intReq);
  SaveState->Read(m_intEna);
  SaveState->Read(m_timerVal);
  SaveState->Read(m_timerOrig);
  SaveState->Read(m_timerRun);
  SaveState->Read(m_timerStart);
  SaveState->Read(m_io);
  SaveState->Read(m_ctrlMode);
  SaveState->Read(m_time);
  SaveState->Read(m_lineEnd);
  SaveState->Read(m_uartClockFrac);
  SaveState->Read(m_frameNumber);
  SaveState->Read(m_gearSel);
  SaveState->Read(m_lightgunMux);

  m_i960.LoadState(SaveState, "Model 2 i960");
  m_tgp.LoadState(SaveState, "Model 2 TGP");
  if (m_model2c)
    m_tgpx4.LoadState(SaveState, "Model 2 TGPx4");
  if (m_model2b)
  {
    m_sharc.LoadState(SaveState, "Model 2 SHARC");
    m_geoSharc.LoadState(SaveState, "Model 2 geometrizer SHARC");
    if (Result::OKAY == SaveState->FindBlock("Model 2 geometrizer"))
    {
      ReadVector(SaveState, m_geoPolyRAM);
      SaveState->Read(m_geoROMAddress);
    }
  }
  m_tiles.LoadState(SaveState);
  m_video3d.LoadState(SaveState);
  m_uart.LoadState(SaveState, "Model 2 UART");
  if (g_fixtureComm) std::fprintf(g_fixtureComm,"X 00000000 00000003 00000000 00000000\n");
  m_comm.LoadState(SaveState);
  m_eeprom.LoadState(SaveState);
  if (m_extra != Extra::None && Result::OKAY == SaveState->FindBlock("Model 2 protection"))
  {
    ReadVector(SaveState, m_protRAM);
    SaveState->Read(m_cryptFirstRead);
    SaveState->Read(m_doaDummy);
    SaveState->Read(m_doaStatus);
    SaveState->Read(m_maxxState);
    SaveState->Read(m_gtxState);
    if (m_extra == Extra::Crypt5881)
      m_crypt5881.LoadState(SaveState);
    if (m_extra == Extra::Comp0229)
      m_comp0229.LoadState(SaveState, "Model 2 317-0229");
  }
  if (m_soundBoard)
    m_soundBoard->LoadState(SaveState);
  if (m_m1SoundBoard)
    m_m1SoundBoard->LoadState(SaveState);
  if (m_driveBoard.present && Result::OKAY == SaveState->FindBlock("Model 2 drive board"))
  {
    SaveState->Read(m_driveBoard.initialized);
    SaveState->Read(m_driveBoard.initCommands);
    SaveState->Read(m_driveBoard.readMode);
  }
  // (a state made without the board leaves it running as it is)
  if (m_wheelBoard && Result::OKAY == SaveState->FindBlock("DriveBoard.2"))
    m_wheelBoard->LoadState(SaveState);
  if (m_billBoard)
    m_billBoard->LoadState(SaveState);   // (restarts if the state has no billboard)

  for (unsigned i = 0; i < m_paletteRAM.size(); i++)
    UpdatePaletteEntry(i);
  m_paletteDirty = false;

  // The frame shown: when paused, the main loop only draws it again
  BuildVideoFrame();
}

// NVRAM: the backup RAM and the EEPROM
void CModel2::SaveNVRAM(CBlockFile *NVRAM)
{
  NVRAM->NewBlock("Model 2 NVRAM", __FILE__);
  WriteVector(NVRAM, m_backupRAM);
  m_eeprom.SaveState(NVRAM);
  NVRAM->Write(&m_dpram[0x100], 0x80);
}

void CModel2::LoadNVRAM(CBlockFile *NVRAM)
{
  if (Result::OKAY != NVRAM->FindBlock("Model 2 NVRAM"))
  {
    ErrorLog("Unable to load Model 2 NVRAM. Save file is corrupt.");
    return;
  }
  ReadVector(NVRAM, m_backupRAM);
  m_eeprom.LoadState(NVRAM);
  NVRAM->Read(&m_dpram[0x100], 0x80);
}

void CModel2::ClearNVRAM(void)
{
  // MAME: nvram_device::DEFAULT_ALL_1
  std::fill(m_backupRAM.begin(), m_backupRAM.end(), 0xFF);
  m_eeprom.Clear();
  std::fill(m_dpram.begin() + 0x100, m_dpram.begin() + 0x180, 0xFF);
}


/******************************************************************************
 Initialization
******************************************************************************/

void CModel2::AttachRenderers(IRender2D *Render2DPtr, IRender3D *Render3DPtr, SuperAA *superAA)
{
  m_render = dynamic_cast<CModel1Render *>(Render2DPtr);
  m_superAA = superAA;
  if (!m_render)
    ErrorLog("Model 2: the 2D renderer is not a Model 1/2 renderer. Nothing will be drawn.");
  else
    m_render->SetWideScreen(m_config["WideScreen"].ValueAsDefault<bool>(false), m_config["WideBackground"].ValueAsDefault<bool>(false));
}

bool CModel2::LoadROMs(const ROMSet &rom_set)
{
  auto loadBytes = [&](const char *region, std::vector<uint8_t> &dest, size_t size, bool required) -> bool
  {
    dest.assign(size, 0);
    ROM rom = rom_set.get_rom(region);
    if (!rom.size)
    {
      if (required)
        ErrorLog("Model 2: ROM region '%s' is missing.", region);
      return !required;
    }
    rom.CopyTo(dest.data(), std::min(rom.size, size));
    return true;
  };

  auto loadWords = [&](const char *region, std::vector<uint32_t> &dest, size_t words, bool required) -> bool
  {
    ROM rom = rom_set.get_rom(region);
    if (!rom.size)
    {
      if (required)
        ErrorLog("Model 2: ROM region '%s' is missing.", region);
      dest.clear();
      return !required;
    }
    if (!words)
    {
      // Power of 2 size, for masking
      words = 1;
      while (words * 4 < rom.size)
        words <<= 1;
    }
    dest.assign(words, 0);
    rom.CopyTo(reinterpret_cast<uint8_t *>(dest.data()), std::min(rom.size, words * 4));
    return true;
  };

  if (!loadBytes("program", m_program, PROGRAM_SIZE, true))
    return false;
  if (!loadBytes("main_data", m_mainData, MAIN_DATA_SIZE, true))
    return false;
  // the TGP's function tables (2B has no TGP)
  if (!loadWords("copro_tables", m_coproTables, 0x10000, !m_model2b && !m_model2c))
    return false;
  if (m_coproTables.empty())
    m_coproTables.assign(0x10000, 0);
  // MAME's region is 8 MB whatever the ROMs fill: the TGP's reads are masked
  // to that, and past the data they read 0 (not the data again)
  loadWords("copro_data", m_coproData, 0x200000, false);
  if (!loadWords("polygons", m_polyROM, 0, true))
    return false;

  ROM textures = rom_set.get_rom("textures");
  m_textureROM.assign(0x1000000 / 2, 0xFFFF);
  if (textures.size)
    textures.CopyTo(reinterpret_cast<uint8_t *>(m_textureROM.data()), std::min<size_t>(textures.size, 0x1000000));

  if (m_original)
  {
    // The Model 1 sound board: program up to 0xC0000 bytes, two MultiPCM sample sets
    loadBytes("sound_program", m_soundProgram, 0xC0000, false);
    loadBytes("mpcm1", m_mpcm1, 0x400000, false);
    loadBytes("mpcm2", m_mpcm2, 0x400000, false);
    return true;
  }
  loadBytes("sound_program", m_soundProgram, 0x80000, false);
  // Some 2A cabinets (Manx TT DX) also have the Model 1 sound board
  if (rom_set.get_rom("m1_sound_program").size)
  {
    loadBytes("m1_sound_program", m_m1SoundProgram, 0xC0000, false);
    loadBytes("mpcm1", m_mpcm1, 0x400000, false);
    loadBytes("mpcm2", m_mpcm2, 0x400000, false);
  }
  // The sound board maps 16 MB of samples at 800000 with a bank bit choosing
  // the upper 8 MB, which no Model 2 game needs: both halves are the same
  loadBytes("samples", m_samples, 0x1000000, false);
  // Digital Sound Board (Sega Touring Car Championship: Z80, Top Skater: 68000)
  if (rom_set.get_rom("mpeg_program").size)
  {
    loadBytes("mpeg_program", m_dsbProgram, 0x20000, false);
    loadBytes("mpeg_music", m_dsbMusic, 0x1000000, false);
  }
  memcpy(&m_samples[0x800000], &m_samples[0], 0x800000);
  return true;
}

Result CModel2::Init(const Game &game, const ROMSet &rom_set)
{
  m_game = game;
  m_original = game.stepping == Game::Stepping::MODEL2;
  m_model2b = game.stepping == Game::Stepping::MODEL2B;
  m_model2c = game.stepping == Game::Stepping::MODEL2C;
  m_layout = LayoutOf(game.name, game.parent);
  m_driveBoard.present = game.driveboard_type == Game::DRIVE_BOARD_SKI || game.driveboard_type == Game::DRIVE_BOARD_MOTION;
  m_driveBoard.ski = game.driveboard_type == Game::DRIVE_BOARD_SKI;
  m_rchase2Drive = game.name == "rchase2" || game.parent == "rchase2";
  // The wheel drive board, if its ROM is there (optional, as Model 3's) and
  // force feedback is on (without, the game runs as with no board)
  m_wheelBoard.reset();
  m_wheelBoardReplies = false;
  if (game.driveboard_type == Game::DRIVE_BOARD_WHEEL && m_config["ForceFeedback"].ValueAsDefault<bool>(false))
  {
    ROM rom = rom_set.get_rom("driveboard_program");
    if (rom.size)
    {
      m_wheelBoardROM.assign(0x10000, 0xFF);
      rom.CopyTo(m_wheelBoardROM.data(), m_wheelBoardROM.size());
      // 2B/2C (Indy 500, Touring Car, Over Rev, Super GT 24h): EPR-18261
      m_wheelBoardReplies = m_model2b || m_model2c;
      if (m_wheelBoardReplies)
        m_wheelBoard = std::make_unique<CModel2DirectDriveBoard>(m_config);
      else
        m_wheelBoard = std::make_unique<CModel2DriveBoard>(m_config);
      if (m_wheelBoard->Init(m_wheelBoardROM.data()) != Result::OKAY)
        m_wheelBoard.reset();
      else
      {
        m_wheelBoard->AttachInputs(m_inputs, game.inputs);
        if (m_outputs)
          m_wheelBoard->AttachOutputs(m_outputs);
      }
    }
  }
  // The billboard, if its ROM is there: it only drives outputs, so (as on
  // Model 3) it's only emulated when there are outputs to send them to
  m_billBoard.reset();
  if (game.driveboard_type == Game::DRIVE_BOARD_BILLBOARD && m_outputs)
  {
    ROM rom = rom_set.get_rom("driveboard_program");
    if (rom.size)
    {
      m_billBoardROM.assign(0x10000, 0xFF);
      rom.CopyTo(m_billBoardROM.data(), m_billBoardROM.size());
      m_billBoard = std::make_unique<CBillBoard>();
      if (m_billBoard->Init(m_billBoardROM.data()) != Result::OKAY)
        m_billBoard.reset();
      else
        m_billBoard->AttachOutputs(m_outputs);
    }
  }

  if (!LoadROMs(rom_set))
    return Result::FAIL;
  InitExtras(game, rom_set);

  m_ram.assign(0x40000, 0);
  m_workRAM.assign(0x100000, 0);
  m_bufferRAM.assign(0x20000 / 4, 0x07800f0f);
  m_backupRAM.assign(0x4000, 0xFF);
  m_paletteRAM.assign(0x4000 / 2, 0);
  m_palette.assign(0x4000 / 2, 0xFF000000);
  m_colorXlat.assign(0xC000 / 2, 0);
  m_textureRAM[0].assign(0x80000, 0);
  m_textureRAM[1].assign(0x80000, 0);
  m_textureDirty[0] = true;
  m_textureDirty[1] = true;
  m_lumaRAM.assign(0x8000, 0);
  m_fbVRAM[0].assign(0x80000 / 2, 0);
  m_fbVRAM[1].assign(0x80000 / 2, 0);
  m_waitStateRAM.assign(0x38, 0);
  m_tgpProgram.assign(0x1000, 0);
  // MAME's dual port RAM (and so the I/O board's view of it) starts at 0; Daytona
  // reads FF in some of it as a linked cabinet. The EEPROM area 100-17F comes from
  // the NVRAM (blank, FF, without one).
  m_dpram.assign(0x800, 0x00);
  std::fill(m_dpram.begin() + 0x100, m_dpram.begin() + 0x180, 0xFF);
  // The communication board: linked to the next machine with the network on
  // (the Network options, as the Model 3 net board), else to itself
  if (m_server && m_game.netboard_present)
  {
    const bool relay = !m_config["NetRelay"].ValueAsDefault<std::string>("").empty();
    const bool indyRelay = relay && m_game.name == Indy500Online::Rom;
    const bool rallyRelay = relay && m_game.name == SrallycOnline::Rom;
    const bool daytonaRelay = relay && m_game.name == DaytonaOnline::Rom;
    const bool sgtRelay = relay && m_game.name == Sgt24hOnline::Rom;
    if (sgtRelay && (m_program.size()<Sgt24h::ProgramBytes ||
        crc32(0,m_program.data(),Sgt24h::ProgramBytes)!=Sgt24h::ProgramCRC))
    {
      ErrorLog("Super GT 24h Online requires the verified original program.");
      return Result::FAIL;
    }
    if (daytonaRelay && (!m_original || crc32(0, m_program.data(), PROGRAM_SIZE) != DaytonaOnline::ProgramCRC))
    {
      ErrorLog("Daytona USA Online requires the unmodified original Model 2 Revision A program (daytona).");
      return Result::FAIL;
    }
    if (rallyRelay && crc32(0, m_program.data(), PROGRAM_SIZE) != SrallycOnline::ProgramCRC)
    {
      ErrorLog("Sega Rally Championship Online requires the unmodified Twin/DX Revision C program (srallyc).");
      return Result::FAIL;
    }
    const bool indyUdp=indyRelay && m_config["IndyPoseUdp"].ValueAsDefault<bool>(true);
    const bool model2Udp=(sgtRelay && m_config["Sgt24hPoseUdp"].ValueAsDefault<bool>(false)) || indyUdp ||
      (rallyRelay && m_config["SrallycPoseUdp"].ValueAsDefault<bool>(true)) ||
      (daytonaRelay && m_config["DaytonaPoseUdp"].ValueAsDefault<bool>(true) && m_config["DaytonaPrediction"].ValueAsDefault<bool>(true));
    m_comm.Init(m_server, m_config["AddressOut"].ValueAs<std::string>(), (uint16_t) m_config["PortOut"].ValueAs<unsigned>(),
                m_config["Model2CommFrameSync"].ValueAsDefault<bool>(false),
                indyRelay || rallyRelay || daytonaRelay || sgtRelay ? m_config["NetRelayTicket"].ValueAsDefault<std::string>("") : "",
                indyRelay ? Indy500Online::Guid : rallyRelay ? SrallycOnline::Guid : daytonaRelay ? DaytonaOnline::Guid : sgtRelay ? Sgt24hOnline::Guid : 0, model2Udp,
                sgtRelay ? m_config["NetSgt24hSeat"].ValueAsDefault<unsigned>(0) : rallyRelay || daytonaRelay ? m_config[daytonaRelay ? "NetDaytonaSeat" : "NetSrallycSeat"].ValueAsDefault<unsigned>(0) : 0,
                sgtRelay ? m_config["NetSgt24hCount"].ValueAsDefault<unsigned>(0) : rallyRelay || daytonaRelay ? m_config[daytonaRelay ? "NetDaytonaCount" : "NetSrallycCount"].ValueAsDefault<unsigned>(0) : 0,
                NativeRoomSettings::HasVideo60(m_config["NetNativeRoomOptions"].ValueAsDefault<unsigned>(0)));
    if (m_comm.DaytonaOnline() && DaytonaMotionCode(m_program))
    {
      m_daytonaPrediction=m_config["DaytonaPrediction"].ValueAsDefault<bool>(true);
      if (std::getenv("SUPERMODEL_DAYTONA_MOTION_TRACE"))
      {
        m_daytonaTrace=std::fopen("daytona-motion.csv","w");
        if (m_daytonaTrace) std::fputs("kind,frame,us,self,peer,race,course,tick,key,x,z,yaw,rx_x,rx_z,tcp_x,tcp_z,shown_x,shown_z,shown_yaw,prediction,udp_gap,udp_seq,udp_age_ms,udp_weight,draw_pc,nearest\n",m_daytonaTrace);
      }
      InfoLog("Daytona USA motion: Rev A draw verified, %s.",m_daytonaPrediction?"presentation enabled":"native draw selected");
    }
    if (m_comm.SrallycOnline())
    {
      m_srallycPrediction=m_config["SrallycPrediction"].ValueAsDefault<bool>(true);
      m_srallycLocalDraw=m_config["SrallycLocalMotion"].ValueAsDefault<bool>(true);
      if (std::getenv("SUPERMODEL_SRALLYC_MOTION_TRACE"))
      {
        m_srallycTrace=std::fopen("srallyc-motion.csv","w");
        if (m_srallycTrace) std::fputs("kind,frame,us,self,peer,race,course,part,x,z,yaw,vx,vz,tcp_x,tcp_z,shown_x,shown_z,shown_yaw,prediction,udp_gap,udp_seq,udp_age_ms,udp_weight,draw_pc,native_key\n",m_srallycTrace);
      }
    }
    if (m_comm.IndyOnline())
    {
      // Check the load, decision, native waiting path and intro phase store.
      if (Get32(m_program,0x2e960) == 0x90a03000 && Get32(m_program,0x2e964) == 0x005ebf68 &&
          Get32(m_program,INDY_ENTRY_PC) == 0x3a152014 && Get32(m_program,0x2e96c) == 0x09fffb04 &&
          Get32(m_program,0x2e978) == 0x08000024 && Get32(m_program,0x2e97c) == 0x09fff8a4 &&
          Get32(m_program,0x2e984) == 0x5ca81e07 && Get32(m_program,0x2e988) == 0x92a83000 &&
          Get32(m_program,0x2e98c) == 0x0053c284 &&
          // The flag callback's countdown load, subtract and expiry branch.
          Get32(m_program,0xbebf4) == 0x000bec10 && Get32(m_program,0xbec10) == 0x59a11010 &&
          Get32(m_program,INDY_FLAG_TIMER_READ_PC) == 0x90ad1000 && Get32(m_program,0xbec18) == 0x8cb03000 &&
          Get32(m_program,0xbec1c) == 0x41000000 && Get32(m_program,0xbec20) == 0x78ad4696 &&
          Get32(m_program,0xbec38) == 0x92ad1000 && Get32(m_program,0xbeca8) == 0x16000110 &&
          Get32(m_program,0xbedd4) == 0x92e83000 && Get32(m_program,0xbedd8) == 0x005ebf68)
        m_i960.SetInstructionGate(INDY_ENTRY_PC, [this] { return IndyEntryInstruction(); });
      else
        m_comm.FailIndyEntry("unverified INDY 500 program revision");

      // The ROM's startup watchdog assumes local board-response cadence.
      // For this verified Indy ROM, expand its guest-side bound during the
      // bounded post-link window and while native ring pairs keep arriving.
      // Hard link failure and prolonged pair silence still take the ROM's
      // original error path. This never waits on a CPU, thread, or socket.
      const bool verifiedWatchdogCode = m_program.size()==PROGRAM_SIZE &&
        crc32(0,m_program.data(),PROGRAM_SIZE)==0x7d073f6e;
      if (verifiedWatchdogCode)
      {
        // The ROM's local 240-tick network watchdog is shorter than relay
        // transit plus the native ring's response cadence. Expand its bound
        // only while the relay link is established and a complete native pair
        // has arrived recently (or during the bounded post-link startup grace).
        // A disconnected or silent stream falls back to the ROM's own error.
        m_i960.SetInstructionHook(0x0a6b5c, [this] {
          if (m_comm.IndyNativeWatchdogGraceActive())
            m_i960.SetReg(23,0x7ffffff0u); // g7: retain the guest compare and success path
        });
        InfoLog("INDY 500 Online: latency-aware guest watchdog enabled for the verified ROM.");
      }
      // Separate from the entry gate: an unknown render path disables only
      // presentation. Verify the copy, the exact draw operands and push/pop.
      const bool motionCode = Get32(m_program,INDY_POSE_RX_PC)==0x90a1215c &&
        Get32(m_program,0xab378)==0x909d1000 && Get32(m_program,0xab37c)==0x92992124 &&
        Get32(m_program,0xab38c)==0x92a9211c && Get32(m_program,0xab3a4)==0x92b12134 &&
        Get32(m_program,0xab450)==0x5c801604 && Get32(m_program,0xab454)==0x09f637ec &&
        Get32(m_program,INDY_DRAW_X_PC)==0x902c2124 && Get32(m_program,0xec74)==0x90342128 &&
        Get32(m_program,INDY_DRAW_Z_PC)==0x903c212c && Get32(m_program,0xec80)==0x92983000 &&
        Get32(m_program,0xec88)==0xb2203000 && Get32(m_program,0xedc4)==0x905a2130 &&
        Get32(m_program,INDY_DRAW_YAW_PC)==0x907a2134 && Get32(m_program,0xee8c)==0x09fffd24 &&
        Get32(m_program,0xee94)==0x92b83000;
      // Only the exact program validated in this diagnostic is eligible.
      // Do not combine with older, mutually exclusive lab substitutions.
      const bool localCollisionRequested=m_config["IndyLocalCollision"].ValueAsDefault<bool>(true);
      const bool localCollisionCode=m_program.size()==PROGRAM_SIZE &&
        crc32(0,m_program.data(),PROGRAM_SIZE)==0x7d073f6e &&
        Get32(m_program,0xac4e8)==0x90b43400 && Get32(m_program,0xac4fc)==0x90bc3400 &&
        Get32(m_program,0xac504)==0x90ac3400 && Get32(m_program,0xac510)==0x908c3400 &&
        Get32(m_program,0xac2ac)==0x90bd3400 && Get32(m_program,0xac2bc)==0x90b53400 &&
        Get32(m_program,0xac2c4)==0x908d3400 && Get32(m_program,0xac2cc)==0x90953400;
      const bool collisionLabConflict=std::getenv("SUPERMODEL_INDY_LAB_LIVE_HISTORY") ||
        std::getenv("SUPERMODEL_INDY_LAB_LOCAL_POSE") || std::getenv("SUPERMODEL_INDY_LAB_COLLISION_READS");
      m_indyLocalCollisionEnabled=IndyLocalCollision::ConfigAllowed(localCollisionRequested,localCollisionCode,collisionLabConflict);
      const bool noCpuRequested=NativeRoomSettings::HasRealPlayers(Indy500Online::Game,
        m_config["NetNativeRoomOptions"].ValueAsDefault<unsigned>(0));
      const bool noCpuCode=m_program.size()==PROGRAM_SIZE && crc32(0,m_program.data(),PROGRAM_SIZE)==0x7d073f6e &&
        Get32(m_program,0xac0cc)==0x90a03000 && Get32(m_program,0xac0d0)==0x00544168 &&
        Get32(m_program,0xac0d4)==0x3d0d2020 && Get32(m_program,0xac0f4)==0x90a03000 &&
        Get32(m_program,0xac0f8)==0x0053c394 && Get32(m_program,0xac0fc)==0x3a05201c &&
        Get32(m_program,0xac100)==0x90803000 && Get32(m_program,0xac104)==0x00544168 &&
        Get32(m_program,0xac108)==0x09fffd78 && Get32(m_program,0xabe80)==0x90203000 &&
        Get32(m_program,0xabebc)==0x09ffbfc4 && Get32(m_program,0xa7e80)==0x90ac2080;
      m_indyNoCpuEnabled=noCpuRequested && noCpuCode;
      if(noCpuRequested && !noCpuCode) m_comm.FailIndyEntry("unverified INDY 500 players-only code");
      if(m_indyNoCpuEnabled) InfoLog("INDY 500 Online: experimental real players only (no CPU cars).");
      // Separate AI detector: exact eight read opcodes in the same verified ROM.
      const bool aiCollisionCode=Get32(m_program,0xa9790)==0x909c6124 && Get32(m_program,0xa9794)==0x9024612c &&
        Get32(m_program,0xa9798)==0x90b46144 && Get32(m_program,0xa979c)==0x90346148 &&
        Get32(m_program,0xa97a0)==0x90942124 && Get32(m_program,0xa97a4)==0x90ec212c &&
        Get32(m_program,0xa97a8)==0x90ac2144 && Get32(m_program,0xa97ac)==0x902c2148;
      m_indyAiLocalCollisionEnabled=m_indyLocalCollisionEnabled && aiCollisionCode;
      if(m_indyLocalCollisionEnabled)
        InfoLog("INDY 500 experimental local AI collision inputs: %s.",
                m_indyAiLocalCollisionEnabled ? "enabled for same-cabinet AI pairs (unvalidated)" : "disabled: unverified AI detector");
      if(localCollisionRequested)
        InfoLog("INDY 500 experimental local collision input: %s.",m_indyLocalCollisionEnabled ?
          "enabled (unvalidated; network peer pose unchanged)" : "disabled: unsupported ROM or conflicting lab switch");
      else
        InfoLog("INDY 500 experimental local collision input: disabled by configuration.");
      m_indyUdpEnabled = motionCode && indyUdp;
      m_indyMotionEnabled = motionCode && m_config["IndyPrediction"].ValueAsDefault<bool>(true);
      m_indySmoothing = std::min(2u,m_config["NetPredictionSmoothing"].ValueAsDefault<unsigned>(1));
      const char* trace = std::getenv("SUPERMODEL_INDY_MOTION_TRACE");
      if (motionCode && trace && std::strcmp(trace,"1")==0)
      {
        m_indyMotionTrace=std::fopen("indy-motion.csv","w");
        if (m_indyMotionTrace)
          std::fputs("kind,frame,us,self,peer,slot,tick,x,z,yaw,draw_x,draw_z,draw_yaw,lead,prediction,udp,udp_gap,udp_age_ms\n",m_indyMotionTrace);
      }
      InfoLog("INDY 500 motion: %s.", m_indyMotionEnabled ? "remote pose prediction on" :
        (motionCode ? "disabled by configuration" : "unverified render path; using native poses"));
      const char* dump = std::getenv("SUPERMODEL_INDY_ENTRY_DUMP");
      m_indyEntryDump = dump && std::strcmp(dump,"1") == 0;
    }

    if (m_comm.DaytonaOnline())
    {
      // Verify the exact program words at the Daytona race-start checkpoint
      // before arming the gate. The instruction is: stob to 0x1090.
      if (Get32(m_program,DAYTONA_ENTRY_PC) == 0x92883000 &&
          Get32(m_program,0x1980) == 0x00501090)
        m_i960.SetInstructionGate(DAYTONA_ENTRY_PC, [this] { return DaytonaEntryInstruction(); });
      else
        m_comm.FailDaytonaEntry("unverified Daytona USA program revision");
    }
  }

  // MAME's colour space conversion ("optimal settings for vf2, fvipers and
  // schamp are bias 64, gain 51")
  for (int i = 0; i < 256; i++)
    m_gamma[i] = (uint8_t) std::max((i - 64.0) * 255.0 / 191.0, 0.0);

  m_i960.AttachBus(this);
  m_i960.SetFetchRegion(0x00000000, PROGRAM_SIZE, m_program.data());
  if (m_original)
  {
    m_i960.SetFetchRegion(0x00200000, 0x20000, m_ram.data());
    m_i960.SetFetchRegion(0x00220000, 0x20000, &m_program[0x20000]);
  }
  else
    m_i960.SetFetchRegion(0x00200000, (UINT32) m_ram.size(), m_ram.data());
  m_i960.SetFetchRegion(0x00500000, (UINT32) m_workRAM.size(), m_workRAM.data());

  m_tgp.AttachBus(this);
  m_tgp.SetProgramROM(m_tgpProgram.data(), (unsigned) m_tgpProgram.size());
  m_tgpx4.AttachBus(this);
  if (m_model2b)
  {
    m_fifoIn.size = m_fifoOut.size = 16;
    m_sharc.AttachBus(this);
    m_sharc.SetBootMode(CSHARC::BOOT_MODE_HOST);
    m_geoCompare = getenv("SUPERMODEL_MODEL2_GEO_COMPARE") != nullptr;
    m_geoLLE = !m_config["HighLevelGeometrizer"].ValueAsDefault<bool>(true) || getenv("SUPERMODEL_MODEL2_GEO_LLE") != nullptr || m_geoCompare;
    m_geoBus.board = this;
    m_geoSharc.AttachBus(&m_geoBus);
    m_geoSharc.SetBootMode(CSHARC::BOOT_MODE_HOST);
    m_geoPolyRAM.assign(0x8000, 0);
  }

  m_eeprom.Init();

  Model2::CVideo::Memory mem;
  mem.bufferRAM = m_bufferRAM.data();
  mem.paletteRAM = m_paletteRAM.data();
  mem.colorXlat = m_colorXlat.data();
  mem.lumaRAM = m_lumaRAM.data();
  mem.textureRAM0 = m_textureRAM[0].data();
  mem.textureRAM1 = m_textureRAM[1].data();
  mem.textureDirty = m_textureDirty;
  mem.gamma = m_gamma;
  mem.polygonROM = m_polyROM.data();
  mem.polygonROMWords = (uint32_t) m_polyROM.size();
  mem.textureROM = m_textureROM.data();
  mem.textureROMWords = (uint32_t) m_textureROM.size();
  m_video3d.Init(mem);
  // Debugging aid: "frame:file" writes the words the rasterizer gets in that frame
  if (const char *trace = getenv("SUPERMODEL_MODEL2_RASTERTRACE"))
  {
    unsigned frame = 0;
    char file[1024] = { 0 };
    if (sscanf(trace, "%u:%1023s", &frame, file) == 2)
    {
      std::string path = file;
      m_video3d.m_pushTrace = [this, frame, path](uint32_t data)
      {
        static FILE *fp = nullptr;
        if (m_frameNumber == frame && !fp)
          fp = fopen(path.c_str(), "w");
        if (fp && m_frameNumber == frame)
          fprintf(fp, "%08X\n", data);
        else if (fp && m_frameNumber != frame)
        {
          fclose(fp);
          fp = nullptr;
        }
      };
    }
  }
  m_videoMemory = mem;
  m_softwareRender = m_config["Model2SoftwareRender"].ValueAsDefault<bool>(false) || getenv("SUPERMODEL_MODEL2_SOFTWARE") != nullptr;
  // quads or triangles, as the Model 3 renderer
  m_video3d.SetGPUQuads(m_config["QuadRendering"].ValueAsDefault<bool>(true));

  if (m_original && rom_set.get_rom("sound_program").size)
  {
    // The Model 1 sound board, linked through the UART both ways
    m_m1SoundBoard = std::make_unique<CModel1SoundBoard>(m_config);
    if (Result::OKAY != m_m1SoundBoard->Init(m_soundProgram.data(), m_soundProgram.size(), m_mpcm1.data(), m_mpcm1.size(), m_mpcm2.data(), m_mpcm2.size()))
      return Result::FAIL;
    m_uart.OnTransmit = [this](uint8_t data)
    {
      if (m_logIO)
        DebugLog("Main -> sound: %02X (frame %llu)\n", data, (unsigned long long) m_frameNumber);
      m_m1SoundBoard->WriteMIDI(data, (m_line + 0.5) / TOTAL_LINES);
    };
    m_m1SoundBoard->SetMIDIOutCallback([this](UINT8 data) { m_uart.ReceiveByte(data); });
  }
  // Sound board (68000 + SCSP), linked through the UART: what the i960
  // sends goes to the SCSP's MIDI input
  else if (!m_original && !m_soundProgram.empty() && rom_set.get_rom("sound_program").size)
  {
    m_soundBoard = std::make_unique<CSoundBoard>(m_config);
    if (Result::OKAY != m_soundBoard->Init(m_soundProgram.data(), m_samples.data()))
      return Result::FAIL;
    // A second sound board, the Model 1 one (Manx TT DX, MAME's manxttdx):
    // the UART's output goes to both, its replies come from the Model 1 board.
    // Its audio is mixed into the SCSP board's frame (one output): attached
    // like a DSB, it runs when the SCSP board does
    if (!m_m1SoundProgram.empty())
    {
      m_m1SoundBoard = std::make_unique<CModel1SoundBoard>(m_config);
      if (Result::OKAY != m_m1SoundBoard->Init(m_m1SoundProgram.data(), m_m1SoundProgram.size(), m_mpcm1.data(), m_mpcm1.size(), m_mpcm2.data(), m_mpcm2.size()))
        return Result::FAIL;
      m_m1SoundBoard->SetMIDIOutCallback([this](UINT8 data) { m_uart.ReceiveByte(data); });
      m_m1SoundMixer = std::make_unique<Model1SoundMixer>(m_m1SoundBoard.get());
      m_soundBoard->AttachDSB(m_m1SoundMixer.get());
    }
    else
    {
      // The SCSP's MIDI output is the UART's input (MAME's midi_out_cb ->
      // write_rxd): the sound program's replies, which some games wait for
      // (Model 2B: Cyber Troopers Virtual-On, Fighting Vipers)
      m_soundBoard->SetMIDIOutCallback([this](UINT8 data) { m_uart.ReceiveByte(data); });
    }
    // The Digital Sound Board (MPEG music), as on Model 3: the UART's output
    // goes to it too (MAME: txd_handler().append) and the SCSP board mixes it
    // in. The type comes from Games.xml's mpeg_board, as Model 3's: MAME's
    // dsbz80 (Z80, Sega Touring Car Championship) is Model 3's DSB1, its dsb2
    // (68000, Top Skater) the DSB2.
    if (!m_dsbProgram.empty() && !m_m1SoundMixer)
    {
      if (game.mpeg_board == Game::MPEG_BOARD_DSB1)
        m_dsb = std::make_unique<CDSB1>(m_config);
      else if (game.mpeg_board == Game::MPEG_BOARD_DSB2)
        m_dsb = std::make_unique<CDSB2>(m_config);
      else
        ErrorLog("No MPEG board type defined in game XML for MPEG ROMs.");
      if (m_dsb)
      {
        if (Result::OKAY != m_dsb->Init(m_dsbProgram.data(), m_dsbMusic.data()))
          return Result::FAIL;
        m_soundBoard->AttachDSB(m_dsb.get());
      }
    }
    m_uart.OnTransmit = [this](uint8_t data)
    {
      if (m_logIO)
        DebugLog("Main -> sound: %02X (frame %llu)\n", data, (unsigned long long) m_frameNumber);
      m_soundBoard->WriteMIDIPort(data);
      if (m_m1SoundBoard)
        m_m1SoundBoard->WriteMIDI(data, (m_line + 0.5) / TOTAL_LINES);
    };
  }
  else
    ErrorLog("Model 2: no sound program, sound board disabled.");
  m_uart.OnRxRdy = [this](bool) { SoundReady(); };
  m_uart.OnTxRdy = [this](bool) { SoundReady(); };

  m_logIO = m_config["Model2LogIO"].ValueAsDefault<bool>(false) || getenv("SUPERMODEL_MODEL2_LOGIO") != nullptr;

  // Debugging aid: "start,end" (hex) of the i960 program disassembled to the log
  if (const char *range = getenv("SUPERMODEL_MODEL2_DISASM"))
  {
    unsigned start = 0, end = 0;
    if (sscanf(range, "%x,%x", &start, &end) == 2)
    {
      for (UINT32 pc = start & ~3u; pc < end; )
      {
        unsigned len = 0;
        std::string text = m_i960.Disassemble(pc, &len);
        InfoLog("%08X: %08X %s\n", pc, Read32(pc), text.c_str());
        pc += len ? len : 4;
      }
    }
  }

  // Print game information
  std::set<std::string> extra_hw;
  if (m_dsb)
    extra_hw.insert(Util::Format() << "Digital Sound Board (Type " << (dynamic_cast<CDSB2 *>(m_dsb.get()) ? 2 : 1) << ")");
  if (m_soundBoard && m_m1SoundBoard)
    extra_hw.insert("Model 1 Sound Board");
  if (m_wheelBoard || m_driveBoard.present)
    extra_hw.insert("Drive Board");
  if (m_extra == Extra::Crypt5881 || m_extra == Extra::Comp0229)
    extra_hw.insert("Security Board");
  if (game.netboard_present)
    extra_hw.insert("Communication Board");
  if (!game.version.empty())
    std::cout << "    Title:          " << game.title << " (" << game.version << ")" << std::endl;
  else
    std::cout << "    Title:          " << game.title << std::endl;
  std::cout << "    ROM Set:        " << game.name << std::endl;
  std::cout << "    Developer:      " << game.manufacturer << std::endl;
  std::cout << "    Year:           " << game.year << std::endl;
  std::cout << "    Hardware:       " << Game::SteppingName(game.stepping) << std::endl;
  if (extra_hw.empty())
    extra_hw.insert("None");
  std::cout << "    Extra Hardware: " << Util::Format(", ").Join(extra_hw) << std::endl;
  std::cout << std::endl;

  InfoLog("Model 2: %s initialized.", m_game.title.c_str());
  return Result::OKAY;
}

CModel2::CModel2(Util::Config::Node &config, CInputs *inputs, COutputs *outputs, std::shared_ptr<CNetServer> server)
  : m_config(config),
    m_inputs(inputs),
    m_outputs(outputs),
    m_tiles(0x3FFF),
    m_server(std::move(server)),
    m_gamma{}
{
}

CModel2::~CModel2(void)
{
  if (m_indyMotionTrace) std::fclose(m_indyMotionTrace);
  if (m_srallycTrace) std::fclose(m_srallycTrace);
  if (m_daytonaTrace) std::fclose(m_daytonaTrace);
}
