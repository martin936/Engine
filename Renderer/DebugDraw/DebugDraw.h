#ifndef __DEBUGDRAW_H__
#define __DEBUGDRAW_H__


#include <vector>
#include "Engine/Maths/Maths.h"

class Packet;

class CDebugDraw
{
public:

	static void Init();

	static void DrawVector(float3& Origin, float3& Vector, float fLength, float4& Color);
	static void DrawCircle(float3& Origin, float3& Normal, float fLength, float4& Color);

	// 2D helpers. Input space depends on engine init mode:
	//   - 3D mode (default): coordinates are clip space ([-1, 1]).
	//   - 2D mode (CEngine::e_Init_2D): coordinates are world space, transformed
	//     by the currently bound 2D camera (C2DCamera).
	// Use the _Screen variants below when you need clip-space input regardless
	// of mode (HUD, menus, debug UI).
	static void DrawLine2D(float2 P1, float2 P2, float4 Color);
	static void DrawArrow2D(float2 Origin, float2 Vector, float fLength, float4 Color);
	static void DrawCircle2D(float2 Origin, float fRadius, float4 Color, int nSegments = 32);
	static void DrawBox2D(float2 Min, float2 Max, float4 Color);
	static void DrawFilledBox2D(float2 Min, float2 Max, float4 Color, int nLines = 64);
	static void DrawFilledCircle2D(float2 Origin, float fRadius, float4 Color, int nSegments = 64);
	// Triangle fan from Center over the closed outline: the shape must be star-shaped around Center.
	static void DrawFilledPolygon2D(float2 Center, const float2* pOutline, int nPoints, float4 Color);

	// Screen-space variants: inputs are always clip space ([-1, 1]), regardless
	// of init mode. Y-aspect compensation is applied to circles so they render
	// round on non-square windows.
	static void DrawCircle2D_Screen(float2 Origin, float fRadius, float4 Color, int nSegments = 32);
	static void DrawBox2D_Screen(float2 Min, float2 Max, float4 Color);
	static void DrawFilledBox2D_Screen(float2 Min, float2 Max, float4 Color);
	static void DrawFilledCircle2D_Screen(float2 Origin, float fRadius, float4 Color, int nSegments = 64);

	static int UpdateShader(Packet* packet, void* pShaderData);
};


#endif
