#include "Engine/Engine.h"
#include "Engine/Renderer/Renderer.h"
#include "Camera2D.h"


C2DCamera::C2DCamera(float2 center, float viewHeight)
	: CCamera()
	, m_Center(center)
	, m_ViewHeight(viewHeight)
{
	RecomputeMatrices();
}


C2DCamera::~C2DCamera()
{
}


void C2DCamera::SetCenter(float2 center)
{
	m_Center = center;
	RecomputeMatrices();
}


void C2DCamera::SetViewHeight(float viewHeight)
{
	m_ViewHeight = viewHeight;
	RecomputeMatrices();
}


float C2DCamera::GetViewWidth() const
{
	return m_ViewHeight * CRenderer::GetAspectRatio();
}


void C2DCamera::Update()
{
	// Aspect can change if the window resizes; recompute every tick is cheap
	// and keeps the projection in sync with the current window.
	RecomputeMatrices();
}


void C2DCamera::RecomputeMatrices()
{
	const float aspect = CRenderer::GetAspectRatio();
	const float viewW  = m_ViewHeight * aspect;

	// View: translate world so the camera center lands at the origin.
	m_View.Eye();
	m_View.m03 = -m_Center.x;
	m_View.m13 = -m_Center.y;

	// Proj: ortho scale on x/y. z is passed through (identity) and w is 1, so
	// no perspective divide. Callers submit 2D draws with a fixed z value
	// (DebugDraw uses 0.5) that lands safely visible under reverse-Z. The
	// identity z keeps ViewProj invertible — needed for screen-space draws
	// that round-trip through ClipToWorld.
	m_Proj.Eye();
	m_Proj.m00 = 2.f / viewW;
	m_Proj.m11 = 2.f / m_ViewHeight;

	// Keep m_ViewProj / m_InvViewProj in sync — ClipToWorld in DebugDraw reads
	// the camera's stored inverse directly, not a global recomputation.
	m_ViewProj    = m_Proj * m_View;
	m_LastViewProj = m_ViewProj;
	m_InvViewProj = inverse(m_ViewProj);

	// Surface plausible accessors for any engine consumer that asks the camera
	// for position/aspect/etc.
	m_vPos         = float3(m_Center.x, m_Center.y, 0.f);
	m_vDir         = float3(0.f, 0.f, 1.f);
	m_vUp          = float3(0.f, 1.f, 0.f);
	m_vRight       = float3(1.f, 0.f, 0.f);
	m_fNearPlane   = -1.f;
	m_fFarPlane    =  1.f;
	m_fAspectRatio = aspect;
	m_fFOV         = 0.f;
}
