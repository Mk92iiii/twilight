#pragma once
#include "recomp.h"
typedef struct RtFunc { uint64_t addr; void (*fn)(Ctx *); } RtFunc;
