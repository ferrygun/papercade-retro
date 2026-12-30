/* This file is part of Snes9x. See LICENSE file. */

#include "snes9x.h"
#include "memmap.h"
#include "ppu.h"
#include "cpuexec.h"
#include "apu.h"
#include "dma.h"
#include "display.h"
#include "srtc.h"
#include "soundux.h"
#include "snapshot.h"

static const char header[16] = "SNES9X_000000002";


bool S9xSaveState(const char *filename)
{
   int chunks = 0;
   FILE *fp = NULL;

   if (!(fp = fopen(filename, "wb")))
      return false;

   chunks += fwrite(&header, sizeof(header), 1, fp);
   chunks += fwrite(&CPU, sizeof(CPU), 1, fp);
   chunks += fwrite(&ICPU, sizeof(ICPU), 1, fp);
   chunks += fwrite(&PPU, sizeof(PPU), 1, fp);
   chunks += fwrite(&DMA, sizeof(DMA), 1, fp);
   chunks += fwrite(Memory.VRAM, VRAM_SIZE, 1, fp);
   chunks += fwrite(Memory.RAM, RAM_SIZE, 1, fp);
   chunks += fwrite(Memory.SRAM, SRAM_SIZE, 1, fp);
   chunks += fwrite(Memory.FillRAM, FILLRAM_SIZE, 1, fp);
   chunks += fwrite(&APU, sizeof(APU), 1, fp);
   chunks += fwrite(&IAPU, sizeof(IAPU), 1, fp);
   chunks += fwrite(IAPU.RAM, 0x10000, 1, fp);
   chunks += fwrite(&SoundData, sizeof(SoundData), 1, fp);

   printf("Saved chunks = %d\n", chunks);

   fclose(fp);

   return chunks == 13;
}

bool S9xLoadState(const char *filename)
{
   uint8_t buffer[512];
   int chunks = 0;
   FILE *fp = NULL;

   if (!(fp = fopen(filename, "rb")))
      return false;

   if (!fread(buffer, 16, 1, fp) || memcmp(header, buffer, sizeof(header)) != 0)
   {
      printf("Wrong header found\n");
      goto fail;
   }

   // At this point we can't go back and a failure will corrupt the state anyway
   S9xReset();

   uint8_t *IAPU_RAM = IAPU.RAM;

   chunks += fread(&CPU, sizeof(CPU), 1, fp);
   chunks += fread(&ICPU, sizeof(ICPU), 1, fp);
   chunks += fread(&PPU, sizeof(PPU), 1, fp);
   chunks += fread(&DMA, sizeof(DMA), 1, fp);
   chunks += fread(Memory.VRAM, VRAM_SIZE, 1, fp);
   chunks += fread(Memory.RAM, RAM_SIZE, 1, fp);
   chunks += fread(Memory.SRAM, SRAM_SIZE, 1, fp);
   chunks += fread(Memory.FillRAM, FILLRAM_SIZE, 1, fp);
   chunks += fread(&APU, sizeof(APU), 1, fp);
   chunks += fread(&IAPU, sizeof(IAPU), 1, fp);
   chunks += fread(IAPU.RAM, 0x10000, 1, fp);
   chunks += fread(&SoundData, sizeof(SoundData), 1, fp);

   printf("Loaded chunks = %d\n", chunks);

   // Fixing up registers and pointers:

   IAPU.PC = IAPU.PC - IAPU.RAM + IAPU_RAM;
   IAPU.DirectPage = IAPU.DirectPage - IAPU.RAM + IAPU_RAM;
   IAPU.WaitAddress1 = IAPU.WaitAddress1 - IAPU.RAM + IAPU_RAM;
   IAPU.WaitAddress2 = IAPU.WaitAddress2 - IAPU.RAM + IAPU_RAM;
   IAPU.RAM = IAPU_RAM;

   FixROMSpeed();
   IPPU.ColorsChanged = true;
   IPPU.OBJChanged = true;
   CPU.InDMA = false;
   S9xFixColourBrightness();
   S9xAPUUnpackStatus();
   S9xFixSoundAfterSnapshotLoad();
   ICPU.ShiftedPB = ICPU.Registers.PB << 16;
   ICPU.ShiftedDB = ICPU.Registers.DB << 16;
   S9xSetPCBase(ICPU.ShiftedPB + ICPU.Registers.PC);
   S9xUnpackStatus();
   S9xFixCycles();
   S9xReschedule();

   fclose(fp);
   return true;

fail:
   fclose(fp);
   return false;
}

/* Sticky Boy: the same snapshot, but to and from a memory buffer. */
size_t S9xStateSize(void)
{
   return sizeof(header) + sizeof(CPU) + sizeof(ICPU) + sizeof(PPU) + sizeof(DMA) + VRAM_SIZE + RAM_SIZE +
          SRAM_SIZE + FILLRAM_SIZE + sizeof(APU) + sizeof(IAPU) + 0x10000 + sizeof(SoundData);
}

#define PUT(src, n) do { memcpy(p, (src), (n)); p += (n); } while (0)
bool S9xSaveStateMem(uint8_t *dst)
{
   uint8_t *p = dst;
   PUT(header, sizeof(header));
   PUT(&CPU, sizeof(CPU)); PUT(&ICPU, sizeof(ICPU)); PUT(&PPU, sizeof(PPU)); PUT(&DMA, sizeof(DMA));
   PUT(Memory.VRAM, VRAM_SIZE); PUT(Memory.RAM, RAM_SIZE); PUT(Memory.SRAM, SRAM_SIZE); PUT(Memory.FillRAM, FILLRAM_SIZE);
   PUT(&APU, sizeof(APU)); PUT(&IAPU, sizeof(IAPU)); PUT(IAPU.RAM, 0x10000); PUT(&SoundData, sizeof(SoundData));
   return (size_t)(p - dst) == S9xStateSize();
}
#undef PUT

/* Sticky Boy: the snapshot as a list of memory blocks, so the frontend can pack it
 * (most of it is empty) straight from and into the emulator's memory. */
static uint8_t *load_iapu_ram;

int S9xStateSections(uint8_t **ptr, size_t *len)
{
   int n = 0;
#define SEC(p_, n_) do { ptr[n] = (uint8_t *)(p_); len[n] = (n_); ++n; } while (0)
   SEC(header, sizeof(header));
   SEC(&CPU, sizeof(CPU)); SEC(&ICPU, sizeof(ICPU)); SEC(&PPU, sizeof(PPU)); SEC(&DMA, sizeof(DMA));
   SEC(Memory.VRAM, VRAM_SIZE); SEC(Memory.RAM, RAM_SIZE); SEC(Memory.SRAM, SRAM_SIZE); SEC(Memory.FillRAM, FILLRAM_SIZE);
   SEC(&APU, sizeof(APU)); SEC(&IAPU, sizeof(IAPU));
   SEC(load_iapu_ram ? load_iapu_ram : IAPU.RAM, 0x10000); SEC(&SoundData, sizeof(SoundData));
#undef SEC
   return n;   /* S9X_STATE_SECTIONS */
}

void S9xLoadStateBegin(void)
{
   S9xReset();
   load_iapu_ram = IAPU.RAM;   /* the IAPU block overwrites the pointer; keep the real one */
}

void S9xLoadStateFinish(void)
{
   uint8_t *IAPU_RAM = load_iapu_ram;
   load_iapu_ram = NULL;
   IAPU.PC = IAPU.PC - IAPU.RAM + IAPU_RAM;
   IAPU.DirectPage = IAPU.DirectPage - IAPU.RAM + IAPU_RAM;
   IAPU.WaitAddress1 = IAPU.WaitAddress1 - IAPU.RAM + IAPU_RAM;
   IAPU.WaitAddress2 = IAPU.WaitAddress2 - IAPU.RAM + IAPU_RAM;
   IAPU.RAM = IAPU_RAM;

   FixROMSpeed();
   IPPU.ColorsChanged = true;
   IPPU.OBJChanged = true;
   CPU.InDMA = false;
   S9xFixColourBrightness();
   S9xAPUUnpackStatus();
   S9xFixSoundAfterSnapshotLoad();
   ICPU.ShiftedPB = ICPU.Registers.PB << 16;
   ICPU.ShiftedDB = ICPU.Registers.DB << 16;
   S9xSetPCBase(ICPU.ShiftedPB + ICPU.Registers.PC);
   S9xUnpackStatus();
   S9xFixCycles();
   S9xReschedule();
}

bool S9xLoadStateMem(const uint8_t *src)
{
   uint8_t *ptr[S9X_STATE_SECTIONS];
   size_t len[S9X_STATE_SECTIONS];
   if (memcmp(header, src, sizeof(header)) != 0)
      return false;
   S9xLoadStateBegin();
   const int n = S9xStateSections(ptr, len);
   const uint8_t *p = src + sizeof(header);
   for (int i = 1; i < n; ++i) { memcpy(ptr[i], p, len[i]); p += len[i]; }
   S9xLoadStateFinish();
   return true;
}
