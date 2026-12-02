#include "Engine/Engine.h"
#include "Engine/Maths/Maths.h"
#include "Engine/Renderer/Text/Text.h"
#include "Engine/Imgui/imgui.h"
#include "Timer.h"
#include "Engine/Device/DeviceManager.h"
#include "Engine/Editor/Adjustables/Adjustables.h"

ADJUSTABLE("Late frame threshold (ms)", float, gs_fLateFrameThresholdMs, 25.f, 0.f, 100.f, "Display")

std::vector<CTimer*> CTimerManager::m_pTimers;


CTimer::CTimer(const char* pName)
{
	sprintf_s(m_cName, "%s", pName);

	m_bUpToDate = true;
	m_bEnabled = false;
	m_fValue = 0.f;
}


void CGPUTimer::Draw()
{
	if (!strcmp(m_cName, "GPU Frame"))
		ImGui::TextColored(ImVec4(0.5f, 1.f, 0.5f, 1.f), "%s : %.5f ms (%.1f fps)", m_cName, GetTime(), 1000.f / GetTime());
	else
		ImGui::TextColored(ImVec4(0.5f, 1.f, 0.5f, 1.f), "%s : %.5f ms", m_cName, GetTime());
}


CCPUTimer::CCPUTimer(const char* pName) : CTimer(pName)
{
	m_fWindowWorst = 0.f;
	m_fLastWorst = 0.f;

#ifdef _WIN32
	QueryPerformanceFrequency(&m_nClockFrequency);
	QueryPerformanceCounter(&m_nWorstWindowStart);
#endif
}



void CCPUTimer::Start()
{
#ifdef _WIN32
	QueryPerformanceCounter(&m_nStartTime);
#endif

	m_bUpToDate = false;
	m_bEnabled = true;
}



void CCPUTimer::Stop()
{
#ifdef _WIN32
	QueryPerformanceCounter(&m_nStopTime);

	m_fValue = 1000.f * (m_nStopTime.QuadPart - m_nStartTime.QuadPart) / m_nClockFrequency.QuadPart;

	UpdateWorst();
#endif

	m_bUpToDate = true;
}


// Spikes last one frame, so the latest value almost never shows them; the worst of each second does.
void CCPUTimer::UpdateWorst()
{
	if (m_nStopTime.QuadPart - m_nWorstWindowStart.QuadPart >= m_nClockFrequency.QuadPart)
	{
		m_fLastWorst = m_fWindowWorst;
		m_fWindowWorst = 0.f;
		m_nWorstWindowStart = m_nStopTime;
	}

	m_fWindowWorst = MAX(m_fWindowWorst, m_fValue);
}


void CCPUTimer::Draw()
{
	ImGui::TextColored(ImVec4(1.f, 0.5f, 0.f, 1.f), "%s : %.5f ms (%.1f fps), worst 1 s : %.3f ms", m_cName, GetTime(), 1000.f / GetTime(), m_fLastWorst);
}



void CTimerManager::AddGPUTimer(const char* pName)
{
	CGPUTimer* pTimer = new CGPUTimer(pName);

	m_pTimers.push_back(pTimer);
}


void CTimerManager::AddCPUTimer(const char* pName)
{
	CCPUTimer* pTimer = new CCPUTimer(pName);

	m_pTimers.push_back(pTimer);
}


void CTimerManager::RefreshTimers()
{
	PrepareNextGPUFrame();

	std::vector<CTimer*>::iterator it;

	for (it = m_pTimers.begin(); it < m_pTimers.end(); it++)
		(*it)->Refresh();
}


CTimer* CTimerManager::GetGPUTimer(const char* pName)
{
	ms_Lock->Take();

	CTimer* pTimer;

	std::vector<CTimer*>::iterator it;

	for (it = m_pTimers.begin(); it < m_pTimers.end(); it++)
		if (strcmp((*it)->m_cName, pName) == 0)
		{
			pTimer = *it;
			ms_Lock->Release();

			return pTimer;
		}

	AddGPUTimer(pName);

	pTimer = m_pTimers.back();

	ms_Lock->Release();

	return pTimer;
}


CTimer* CTimerManager::GetCPUTimer(const char* pName)
{
	ms_Lock->Take();

	CTimer* pTimer;

	std::vector<CTimer*>::iterator it;

	for (it = m_pTimers.begin(); it < m_pTimers.end(); it++)
		if (strcmp((*it)->m_cName, pName) == 0)
		{
			pTimer = *it;
			ms_Lock->Release();

			return pTimer;
		}

	AddCPUTimer(pName);

	pTimer = m_pTimers.back();

	ms_Lock->Release();

	return pTimer;
}


// Longest frame of the last full second: a missed vblank shows here even when the average hides it.
static float UpdateWorstFrameMs(float frameMs)
{
	static const float WINDOW_MS = 1000.f;
	static float s_fWindowElapsedMs = 0.f;
	static float s_fWindowWorstMs = 0.f;
	static float s_fLastWorstMs = 0.f;

	s_fWindowElapsedMs += frameMs;
	s_fWindowWorstMs = MAX(s_fWindowWorstMs, frameMs);

	if (s_fWindowElapsedMs >= WINDOW_MS)
	{
		s_fLastWorstMs = s_fWindowWorstMs;
		s_fWindowElapsedMs = 0.f;
		s_fWindowWorstMs = 0.f;
	}

	return s_fLastWorstMs;
}


// Frames above the threshold in the last full 10 s: one number to compare present setups by.
static int UpdateLateFrameCount(float frameMs)
{
	static const float WINDOW_MS = 10000.f;
	static float s_fWindowElapsedMs = 0.f;
	static int   s_nWindowLateFrames = 0;
	static int   s_nLastLateFrames = 0;

	s_fWindowElapsedMs += frameMs;

	if (frameMs > gs_fLateFrameThresholdMs)
		s_nWindowLateFrames++;

	if (s_fWindowElapsedMs >= WINDOW_MS)
	{
		s_nLastLateFrames = s_nWindowLateFrames;
		s_fWindowElapsedMs = 0.f;
		s_nWindowLateFrames = 0;
	}

	return s_nLastLateFrames;
}


// Time between gameplay frames, waits for rendering and present included: the frame rate the player sees,
// unlike "CPU Frame" which only times the rendering work. Smoothed so the number is readable.
static void DrawFramePacing()
{
	static const float SMOOTHING = 0.05f;
	static float s_fSmoothedMs = 0.f;

	const float frameMs = CEngine::GetFrameDuration().MillisecondsF();
	s_fSmoothedMs = s_fSmoothedMs > 0.f ? s_fSmoothedMs + SMOOTHING * (frameMs - s_fSmoothedMs) : frameMs;

	const float fps = s_fSmoothedMs > 0.f ? 1000.f / s_fSmoothedMs : 0.f;
	ImGui::TextColored(ImVec4(1.f, 1.f, 1.f, 1.f), "Frame : %.3f ms (%.1f fps)", s_fSmoothedMs, fps);
	ImGui::TextColored(ImVec4(1.f, 1.f, 1.f, 1.f), "Worst frame (1 s) : %.3f ms", UpdateWorstFrameMs(frameMs));
	ImGui::TextColored(ImVec4(1.f, 1.f, 1.f, 1.f), "Late frames (10 s) : %d", UpdateLateFrameCount(frameMs));
	ImGui::TextColored(ImVec4(1.f, 1.f, 1.f, 1.f), "Swapchain : %s, %u images, %u x %u", CDeviceManager::GetPresentModeName(), CDeviceManager::GetSwapchainImageCount(), CDeviceManager::GetDeviceWidth(), CDeviceManager::GetDeviceHeight());
}


void CTimerManager::ShowTimers()
{
	ImGui::SetNextWindowPos(ImVec2(0.f, 0.f), ImGuiCond_Once);
	ImGui::SetNextWindowBgAlpha(0.3f);

	ImGui::Begin("Performance Counters", nullptr, ImGuiWindowFlags_AlwaysAutoResize);

	DrawFramePacing();

	std::vector<CTimer*>::iterator it;

	for (it = m_pTimers.begin(); it < m_pTimers.end(); it++)
	{
		if (!(*it)->m_bEnabled)
			continue;

		(*it)->Draw();
	}

	ImGui::End();
}