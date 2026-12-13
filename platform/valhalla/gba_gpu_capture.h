#pragma once
#include "gba_gpu_rec.h"
namespace gba { class GbaBus; class GbaPpu; }
void gbagpu_capture_attach(gba::GbaBus* bus, gba::GbaPpu* ppu, bool verify);
const GbaGpuRec* gbagpu_capture_rec();
