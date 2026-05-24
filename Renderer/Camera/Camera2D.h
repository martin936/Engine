#ifndef __CAMERA_2D_H__
#define __CAMERA_2D_H__


#include "CameraBase.h"


// Orthographic 2D camera. Defines a world-space view rectangle: viewHeight in
// world units centered at (m_Center), with width derived from the window
// aspect. No rotation. Produces a ViewProj that maps world coords directly to
// clip space; depth output is a fixed safely-visible constant under reverse-Z.
class C2DCamera : public CCamera
{
public:

	C2DCamera(float2 center = float2(0.f, 0.f), float viewHeight = 1.f);
	~C2DCamera();

	void   SetCenter(float2 center);
	void   SetViewHeight(float viewHeight);

	float2 GetCenter()     const { return m_Center; }
	float  GetViewHeight() const { return m_ViewHeight; }
	float  GetViewWidth()  const;

	void Update() override;

private:

	void RecomputeMatrices();

	float2 m_Center;
	float  m_ViewHeight;
};


#endif
