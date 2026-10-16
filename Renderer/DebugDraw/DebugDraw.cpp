#include "Engine/Engine.h"
#include "Engine/Renderer/Renderer.h"
#include "Engine/Device/DeviceManager.h"
#include "Engine/Renderer/GameRenderPass.h"
#include "Engine/Renderer/Camera/CameraBase.h"
#include "Engine/Renderer/Window/Window.h"
#include "DebugDraw.h"
#include <math.h>


// 2D draws ride the existing 3D debug pass: vertices go through ViewProj in
// the shader. In 3D mode the screen-space helpers feed pre-inverted clip
// positions so the round-trip is identity. In 2D mode the world helpers feed
// world coords directly and the 2D camera's ortho ViewProj projects them; the
// screen helpers still round-trip (works for any camera since it's identity
// mathematically).
//
// Canonical z for all 2D draws: 0.5. Sits in the middle of the reverse-Z [0,1]
// range so the GEqual depth test always passes against the cleared target.


void DebugDraw_EntryPoint()
{
	CRenderer::SetViewProjConstantBuffer(0);

	CRenderer::DrawPackets(e_RenderType_3D_Debug);
}


void DebugDrawSolid_EntryPoint()
{
	CRenderer::SetViewProjConstantBuffer(0);

	CRenderer::DrawPackets(e_RenderType_3D_Debug_Alpha);
}


void CDebugDraw::Init()
{
	if (CRenderPass::BeginGraphics(ERenderPassId::e_DebugDraw, "Debug Draw"))
	{
		CRenderPass::BindResourceToWrite(0, CDeferredRenderer::GetToneMappedTarget(), CRenderPass::e_RenderTarget);
		CRenderPass::BindDepthStencil(CDeferredRenderer::GetDepthTarget());

		CRenderer::SetVertexLayout(e_Vertex_Layout_Standard);

		CRenderPass::BindProgram("DebugDraw", "DebugDraw");

		CRenderPass::SetRasterizerState(ERasterFillMode::e_FillMode_WireFrame, ERasterCullMode::e_CullMode_None);
		CRenderPass::SetDepthState(true, ECmpFunc::e_CmpFunc_GEqual, false);

		CRenderPass::SetPrimitiveTopology(ETopology::e_Topology_LineList);

		CRenderPass::SetEntryPoint(DebugDraw_EntryPoint);

		CRenderPass::End();
	}

	if (CRenderPass::BeginGraphics(ERenderPassId::e_DebugDrawSolid, "Debug Draw Solid"))
	{
		CRenderPass::BindResourceToWrite(0, CDeferredRenderer::GetToneMappedTarget(), CRenderPass::e_RenderTarget);
		CRenderPass::BindDepthStencil(CDeferredRenderer::GetDepthTarget());

		CRenderer::SetVertexLayout(e_Vertex_Layout_Standard);

		CRenderPass::BindProgram("DebugDraw", "DebugDraw");

		CRenderPass::SetRasterizerState(ERasterFillMode::e_FillMode_Solid, ERasterCullMode::e_CullMode_None);
		CRenderPass::SetDepthState(true, ECmpFunc::e_CmpFunc_GEqual, false);
		CRenderPass::SetBlendState(EBlendState::e_BlendState_AlphaBlend);

		CRenderPass::SetPrimitiveTopology(ETopology::e_Topology_TriangleList);

		CRenderPass::SetEntryPoint(DebugDrawSolid_EntryPoint);

		CRenderPass::End();
	}
}


void CDebugDraw::DrawVector(float3& Origin, float3& Vector, float fLength, float4& Color)
{
	PacketList* packets = CPacketBuilder::BuildLine(Origin, Origin + fLength * Vector, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug);
}


void CDebugDraw::DrawCircle(float3& Origin, float3& Normal, float fRadius, float4& Color)
{
	PacketList* packets = CPacketBuilder::BuildCircle(Origin, Normal, fRadius, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug);
}


static const float kDraw2DZ = 0.5f;


static bool Is2DMode()
{
	return (CEngine::GetInitFlags() & CEngine::e_Init_2D) != 0;
}


// Transform a clip-space point into world space using the current camera, so
// the ViewProj re-application in the shader lands it back at the intended clip
// position.
static float3 ClipToWorld(float2 clipXY, float clipZ)
{
	CCamera* pCamera = CRenderer::GetCurrentCamera();
	float4x4 invVP = pCamera->GetInvViewProjMatrix();

	float4 clip(clipXY.x, clipXY.y, clipZ, 1.f);
	float4 hw = invVP * clip;

	float invW = 1.f / hw.w;
	return float3(hw.x * invW, hw.y * invW, hw.z * invW);
}


// ---- Screen-space (clip-space) primitives ---------------------------------

// File-local: no external caller needs raw screen-space lines today. Promote
// to a public CDebugDraw method if/when one does.
static void DrawLine2DScreen(float2 P1, float2 P2, float4 Color)
{
	float3 W1 = ClipToWorld(P1, kDraw2DZ);
	float3 W2 = ClipToWorld(P2, kDraw2DZ);

	PacketList* packets = CPacketBuilder::BuildLine(W1, W2, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug);
}


// File-local: only reached via the DrawArrow2D mode dispatcher.
static void DrawArrow2DScreen(float2 Origin, float2 Vector, float fLength, float4 Color)
{
	const float2 end(Origin.x + Vector.x * fLength, Origin.y + Vector.y * fLength);

	const float headLen = fLength * 0.25f;
	const float cosA    = -0.8660254f;
	const float sinA    =  0.5f;

	const float2 head1Dir(Vector.x * cosA - Vector.y * sinA,  Vector.x * sinA + Vector.y * cosA);
	const float2 head2Dir(Vector.x * cosA + Vector.y * sinA, -Vector.x * sinA + Vector.y * cosA);

	const float2 tip1(end.x + head1Dir.x * headLen, end.y + head1Dir.y * headLen);
	const float2 tip2(end.x + head2Dir.x * headLen, end.y + head2Dir.y * headLen);

	DrawLine2DScreen(Origin, end,  Color);
	DrawLine2DScreen(end,    tip1, Color);
	DrawLine2DScreen(end,    tip2, Color);
}


void CDebugDraw::DrawCircle2D_Screen(float2 Origin, float fRadius, float4 Color, int nSegments)
{
	if (nSegments < 3)
		nSegments = 3;

	const float aspect = CRenderer::GetAspectRatio();
	float2 prev(Origin.x + fRadius, Origin.y);
	for (int i = 1; i <= nSegments; ++i)
	{
		float a = (float)i / (float)nSegments * 6.28318530718f;
		float2 cur(Origin.x + cosf(a) * fRadius, Origin.y + sinf(a) * fRadius * aspect);
		DrawLine2DScreen(prev, cur, Color);
		prev = cur;
	}
}


void CDebugDraw::DrawBox2D_Screen(float2 Min, float2 Max, float4 Color)
{
	DrawLine2DScreen(float2(Min.x, Min.y), float2(Max.x, Min.y), Color);
	DrawLine2DScreen(float2(Max.x, Min.y), float2(Max.x, Max.y), Color);
	DrawLine2DScreen(float2(Max.x, Max.y), float2(Min.x, Max.y), Color);
	DrawLine2DScreen(float2(Min.x, Max.y), float2(Min.x, Min.y), Color);
}


void CDebugDraw::DrawFilledBox2D_Screen(float2 Min, float2 Max, float4 Color)
{
	float3 center = ClipToWorld(float2((Min.x + Max.x) * 0.5f, (Min.y + Max.y) * 0.5f), kDraw2DZ);

	float3 perimeter[4] = {
		ClipToWorld(float2(Min.x, Min.y), kDraw2DZ),
		ClipToWorld(float2(Max.x, Min.y), kDraw2DZ),
		ClipToWorld(float2(Max.x, Max.y), kDraw2DZ),
		ClipToWorld(float2(Min.x, Max.y), kDraw2DZ),
	};

	PacketList* packets = CPacketBuilder::BuildTriangleFan(center, perimeter, 4, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug_Alpha);
}


void CDebugDraw::DrawFilledCircle2D_Screen(float2 Origin, float fRadius, float4 Color, int nSegments)
{
	if (nSegments < 3)
		nSegments = 3;

	const float aspect = CRenderer::GetAspectRatio();

	float3 center = ClipToWorld(Origin, kDraw2DZ);

	const int  kMaxSeg = 256;
	float3     perimeter[kMaxSeg];
	if (nSegments > kMaxSeg)
		nSegments = kMaxSeg;

	for (int i = 0; i < nSegments; ++i)
	{
		const float a = (float)i / (float)nSegments * 6.28318530718f;
		const float2 clip(Origin.x + cosf(a) * fRadius, Origin.y + sinf(a) * fRadius * aspect);
		perimeter[i] = ClipToWorld(clip, kDraw2DZ);
	}

	PacketList* packets = CPacketBuilder::BuildTriangleFan(center, perimeter, nSegments, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug_Alpha);
}


// ---- World-space (2D-mode) primitives -------------------------------------

static void DrawLine2D_World(float2 P1, float2 P2, float4 Color)
{
	float3 W1(P1.x, P1.y, kDraw2DZ);
	float3 W2(P2.x, P2.y, kDraw2DZ);

	PacketList* packets = CPacketBuilder::BuildLine(W1, W2, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug);
}


static void DrawArrow2D_World(float2 Origin, float2 Vector, float fLength, float4 Color)
{
	const float2 end(Origin.x + Vector.x * fLength, Origin.y + Vector.y * fLength);

	const float headLen = fLength * 0.25f;
	const float cosA    = -0.8660254f;
	const float sinA    =  0.5f;

	const float2 head1Dir(Vector.x * cosA - Vector.y * sinA,  Vector.x * sinA + Vector.y * cosA);
	const float2 head2Dir(Vector.x * cosA + Vector.y * sinA, -Vector.x * sinA + Vector.y * cosA);

	const float2 tip1(end.x + head1Dir.x * headLen, end.y + head1Dir.y * headLen);
	const float2 tip2(end.x + head2Dir.x * headLen, end.y + head2Dir.y * headLen);

	DrawLine2D_World(Origin, end,  Color);
	DrawLine2D_World(end,    tip1, Color);
	DrawLine2D_World(end,    tip2, Color);
}


static void DrawCircle2D_World(float2 Origin, float fRadius, float4 Color, int nSegments)
{
	if (nSegments < 3)
		nSegments = 3;

	// No aspect correction: world space is uniform.
	float2 prev(Origin.x + fRadius, Origin.y);
	for (int i = 1; i <= nSegments; ++i)
	{
		float a = (float)i / (float)nSegments * 6.28318530718f;
		float2 cur(Origin.x + cosf(a) * fRadius, Origin.y + sinf(a) * fRadius);
		DrawLine2D_World(prev, cur, Color);
		prev = cur;
	}
}


static void DrawBox2D_World(float2 Min, float2 Max, float4 Color)
{
	DrawLine2D_World(float2(Min.x, Min.y), float2(Max.x, Min.y), Color);
	DrawLine2D_World(float2(Max.x, Min.y), float2(Max.x, Max.y), Color);
	DrawLine2D_World(float2(Max.x, Max.y), float2(Min.x, Max.y), Color);
	DrawLine2D_World(float2(Min.x, Max.y), float2(Min.x, Min.y), Color);
}


static void DrawFilledBox2D_World(float2 Min, float2 Max, float4 Color)
{
	float3 center((Min.x + Max.x) * 0.5f, (Min.y + Max.y) * 0.5f, kDraw2DZ);

	float3 perimeter[4] = {
		float3(Min.x, Min.y, kDraw2DZ),
		float3(Max.x, Min.y, kDraw2DZ),
		float3(Max.x, Max.y, kDraw2DZ),
		float3(Min.x, Max.y, kDraw2DZ),
	};

	PacketList* packets = CPacketBuilder::BuildTriangleFan(center, perimeter, 4, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug_Alpha);
}


static void DrawFilledCircle2D_World(float2 Origin, float fRadius, float4 Color, int nSegments)
{
	if (nSegments < 3)
		nSegments = 3;

	float3 center(Origin.x, Origin.y, kDraw2DZ);

	const int  kMaxSeg = 256;
	float3     perimeter[kMaxSeg];
	if (nSegments > kMaxSeg)
		nSegments = kMaxSeg;

	// No aspect correction in world space.
	for (int i = 0; i < nSegments; ++i)
	{
		const float a = (float)i / (float)nSegments * 6.28318530718f;
		perimeter[i] = float3(Origin.x + cosf(a) * fRadius, Origin.y + sinf(a) * fRadius, kDraw2DZ);
	}

	PacketList* packets = CPacketBuilder::BuildTriangleFan(center, perimeter, nSegments, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug_Alpha);
}


// ---- Mode-dispatching entry points ----------------------------------------

void CDebugDraw::DrawLine2D(float2 P1, float2 P2, float4 Color)
{
	if (Is2DMode()) DrawLine2D_World(P1, P2, Color);
	else            DrawLine2DScreen(P1, P2, Color);
}


void CDebugDraw::DrawArrow2D(float2 Origin, float2 Vector, float fLength, float4 Color)
{
	if (Is2DMode()) DrawArrow2D_World(Origin, Vector, fLength, Color);
	else            DrawArrow2DScreen(Origin, Vector, fLength, Color);
}


void CDebugDraw::DrawCircle2D(float2 Origin, float fRadius, float4 Color, int nSegments)
{
	if (Is2DMode()) DrawCircle2D_World (Origin, fRadius, Color, nSegments);
	else            DrawCircle2D_Screen(Origin, fRadius, Color, nSegments);
}


void CDebugDraw::DrawBox2D(float2 Min, float2 Max, float4 Color)
{
	if (Is2DMode()) DrawBox2D_World (Min, Max, Color);
	else            DrawBox2D_Screen(Min, Max, Color);
}


void CDebugDraw::DrawFilledBox2D(float2 Min, float2 Max, float4 Color, int /*nLines*/)
{
	if (Is2DMode()) DrawFilledBox2D_World (Min, Max, Color);
	else            DrawFilledBox2D_Screen(Min, Max, Color);
}


void CDebugDraw::DrawFilledCircle2D(float2 Origin, float fRadius, float4 Color, int nSegments)
{
	if (Is2DMode()) DrawFilledCircle2D_World (Origin, fRadius, Color, nSegments);
	else            DrawFilledCircle2D_Screen(Origin, fRadius, Color, nSegments);
}


void CDebugDraw::DrawFilledPolygon2D(float2 Center, const float2* pOutline, int nPoints, float4 Color)
{
	if (nPoints < 3)
		return;

	const int kMaxPoints = 256;
	if (nPoints > kMaxPoints)
		nPoints = kMaxPoints;

	const bool b2D = Is2DMode();

	float3 outline[kMaxPoints];
	for (int i = 0; i < nPoints; ++i)
		outline[i] = b2D ? float3(pOutline[i].x, pOutline[i].y, kDraw2DZ) : ClipToWorld(pOutline[i], kDraw2DZ);

	float3 center = b2D ? float3(Center.x, Center.y, kDraw2DZ) : ClipToWorld(Center, kDraw2DZ);

	PacketList* packets = CPacketBuilder::BuildTriangleFan(center, outline, nPoints, Color, CDebugDraw::UpdateShader);
	CPacketManager::AddPacketList(*packets, false, e_RenderType_3D_Debug_Alpha);
}


int CDebugDraw::UpdateShader(Packet* packet, void* p_pShaderData)
{
	CRenderer::SShaderData* pShaderData = (CRenderer::SShaderData*)p_pShaderData;

	if (pShaderData->m_nCurrentPass > 0)
		return -1;

	return 1;
}
