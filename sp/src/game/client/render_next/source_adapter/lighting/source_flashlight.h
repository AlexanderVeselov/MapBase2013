#pragma once

#include "../../core/flashlight.h"

struct FlashlightState_t;

// The flashlight with the projection of CClientShadowMgr::BuildPerspectiveWorldToFlashlightMatrix.
Flashlight MakeSourceFlashlight(FlashlightState_t const& state);
