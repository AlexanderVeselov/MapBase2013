#include "cbase.h"
#include "source_flashlight.h"

#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/itexture.h"
#include "mathlib/vmatrix.h"

#include <cmath>

Flashlight MakeSourceFlashlight(FlashlightState_t const& state)
{
    matrix3x4_t orientation;
    QuaternionMatrix(state.m_quatOrientation, orientation);
    Vector forward, left, up;
    MatrixGetColumn(orientation, 0, forward);
    MatrixGetColumn(orientation, 1, left);
    MatrixGetColumn(orientation, 2, up);

    // BuildWorldToShadowMatrix, including its axis permutation.
    VMatrix basis;
    basis.Identity();
    basis.SetForward(left);
    basis.SetLeft(up);
    basis.SetUp(forward);
    VMatrix world_to_shadow_view = basis.Transpose();
    Vector translation;
    Vector3DMultiply(world_to_shadow_view, state.m_vecLightOrigin, translation);
    world_to_shadow_view.SetTranslation(-translation);

    VMatrix perspective, world_to_texture;
    MatrixBuildPerspective(perspective, state.m_fHorizontalFOVDegrees, state.m_fVerticalFOVDegrees,
        state.m_NearZ, state.m_FarZ);
    MatrixMultiply(perspective, world_to_shadow_view, world_to_texture);

    Flashlight light = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            light.world_to_texture[i][j] = world_to_texture[i][j];
    Vector const right = -left;
    state.m_vecLightOrigin.CopyToArray(light.origin);
    forward.CopyToArray(light.forward);
    right.CopyToArray(light.right);
    up.CopyToArray(light.up);
    light.tan_half_fov[0] = tanf(DEG2RAD(state.m_fHorizontalFOVDegrees) * 0.5f);
    light.tan_half_fov[1] = tanf(DEG2RAD(state.m_fVerticalFOVDegrees) * 0.5f);
    light.near_z = state.m_NearZ;
    light.far_z = state.m_FarZ;
    light.attenuation[0] = state.m_fConstantAtten;
    light.attenuation[1] = state.m_fLinearAtten;
    light.attenuation[2] = state.m_fQuadraticAtten;
    // BaseVSShader.h SetFlashLightColorFromState: r_flashlightbrightness with HDR, 2 without,
    // times 2.5 where blending is sRGB-correct.
    static ConVarRef r_flashlightbrightness("r_flashlightbrightness");
    float scale = r_flashlightbrightness.IsValid() ? r_flashlightbrightness.GetFloat() : 0.25f;
    if (!g_pMaterialSystemHardwareConfig->GetHDREnabled())
        scale = 2.0f;
    if (g_pMaterialSystemHardwareConfig->UsesSRGBCorrectBlending())
        scale *= 2.5f;
    for (int i = 0; i < 3; ++i)
        light.color[i] = state.m_Color[i] * scale;
    // ShadowAttenFromState: a tenth where blending is sRGB-correct, which otherwise lightens the shadows.
    light.shadow_atten = state.m_flShadowAtten * (g_pMaterialSystemHardwareConfig->UsesSRGBCorrectBlending() ? 0.1f : 1.0f);
    // DoShadowPoisson16Sample: a disk of 2 * m_flShadowFilterSize texels of a
    // m_flShadowMapResolution map, here in texture space.
    light.shadow_filter = 2.0f * state.m_flShadowFilterSize / MAX(state.m_flShadowMapResolution, 1.0f);
    light.shadows = state.m_bEnableShadows;
    if (state.m_pSpotlightTexture)
        Q_strncpy(light.texture, state.m_pSpotlightTexture->GetName(), sizeof(light.texture));
    return light;
}
