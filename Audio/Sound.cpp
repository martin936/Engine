#include "Sound.h"

#include "Engine/Engine.h"
#include "Engine/Editor/Adjustables/Adjustables.h"
#include "Engine/Misc/FileSystem.h"
#include "Engine/Misc/Mutex.h"

#include <windows.h>
#include <xaudio2.h>

#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#pragma comment(lib, "xaudio2.lib")

ADJUSTABLE("Master volume", float, gs_fMasterVolume, 1.f, 0.f, 2.f, "Audio")

static const int   MAX_PLAYING_VOICES = 48;    // past this, new sounds are dropped rather than cutting others off.
static const float MAX_PITCH = 4.f;

struct SLoadedSound
{
	std::string       m_Path;
	WAVEFORMATEX      m_Format;
	std::vector<BYTE> m_Samples;
};

static IXAudio2*                     s_pXAudio = nullptr;
static IXAudio2MasteringVoice*       s_pMasterVoice = nullptr;
static std::vector<SLoadedSound>     s_Sounds;
static std::vector<IXAudio2SourceVoice*> s_PlayingVoices;
static CMutex*                       s_pLock = nullptr;    // Play may come from the gameplay thread while Load runs elsewhere.


void CSound::Init()
{
	s_pLock = CMutex::Create();

	// XAudio2 needs COM on this thread; an apartment already set up by someone else is fine too.
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);

	if (FAILED(XAudio2Create(&s_pXAudio, 0, XAUDIO2_DEFAULT_PROCESSOR)))
	{
		s_pXAudio = nullptr;
		return;
	}

	if (FAILED(s_pXAudio->CreateMasteringVoice(&s_pMasterVoice)))
	{
		s_pXAudio->Release();
		s_pXAudio = nullptr;
		s_pMasterVoice = nullptr;
	}
}


void CSound::Terminate()
{
	for (IXAudio2SourceVoice* pVoice : s_PlayingVoices)
		pVoice->DestroyVoice();

	s_PlayingVoices.clear();

	if (s_pMasterVoice != nullptr)
		s_pMasterVoice->DestroyVoice();

	if (s_pXAudio != nullptr)
		s_pXAudio->Release();

	s_pMasterVoice = nullptr;
	s_pXAudio = nullptr;
	s_Sounds.clear();

	delete s_pLock;
	s_pLock = nullptr;
}


// Walks the RIFF chunks for "fmt " and "data"; only uncompressed PCM is accepted.
static bool ReadWav(const char* pPath, SLoadedSound& sound)
{
	FILE* pFile = nullptr;
	if (FileSystem::FOpenS(&pFile, pPath, "rb") != 0 || pFile == nullptr)
		return false;

	char  riff[4];
	DWORD riffSize = 0;
	char  wave[4];

	bool bHasFormat = false;
	bool bHasData = false;

	if (fread(riff, 1, 4, pFile) == 4 && fread(&riffSize, 4, 1, pFile) == 1 && fread(wave, 1, 4, pFile) == 4 &&
		memcmp(riff, "RIFF", 4) == 0 && memcmp(wave, "WAVE", 4) == 0)
	{
		char  chunkId[4];
		DWORD chunkSize = 0;

		while (fread(chunkId, 1, 4, pFile) == 4 && fread(&chunkSize, 4, 1, pFile) == 1)
		{
			if (memcmp(chunkId, "fmt ", 4) == 0)
			{
				ZeroMemory(&sound.m_Format, sizeof(sound.m_Format));
				const DWORD readSize = MIN(chunkSize, static_cast<DWORD>(sizeof(PCMWAVEFORMAT)));
				bHasFormat = fread(&sound.m_Format, 1, readSize, pFile) == readSize && sound.m_Format.wFormatTag == WAVE_FORMAT_PCM;
				fseek(pFile, chunkSize - readSize, SEEK_CUR);
			}
			else if (memcmp(chunkId, "data", 4) == 0)
			{
				sound.m_Samples.resize(chunkSize);
				bHasData = fread(sound.m_Samples.data(), 1, chunkSize, pFile) == chunkSize;
			}
			else
			{
				fseek(pFile, chunkSize, SEEK_CUR);
			}

			if (chunkSize & 1)
				fseek(pFile, 1, SEEK_CUR);    // chunks are padded to an even size.
		}
	}

	fclose(pFile);
	return bHasFormat && bHasData;
}


CSound::SoundId CSound::Load(const char* pPath)
{
	s_pLock->Take();

	for (int i = 0; i < static_cast<int>(s_Sounds.size()); i++)
	{
		if (s_Sounds[i].m_Path == pPath)
		{
			s_pLock->Release();
			return i;
		}
	}

	SLoadedSound sound;
	sound.m_Path = pPath;

	SoundId id = INVALID_SOUND;

	if (ReadWav(pPath, sound))
	{
		s_Sounds.push_back(sound);
		id = static_cast<SoundId>(s_Sounds.size()) - 1;
	}

	s_pLock->Release();
	return id;
}


void CSound::ReleaseFinishedVoices()
{
	for (size_t i = 0; i < s_PlayingVoices.size();)
	{
		XAUDIO2_VOICE_STATE state;
		s_PlayingVoices[i]->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);

		if (state.BuffersQueued == 0)
		{
			s_PlayingVoices[i]->DestroyVoice();
			s_PlayingVoices.erase(s_PlayingVoices.begin() + i);
		}
		else
			i++;
	}
}


// One short-lived source voice per play; finished ones are destroyed on the next play.
void CSound::Play(SoundId sound, float volume, float pitch)
{
	if (s_pXAudio == nullptr || sound < 0 || volume <= 0.f || gs_fMasterVolume <= 0.f)
		return;

	s_pLock->Take();

	ReleaseFinishedVoices();

	if (sound < static_cast<SoundId>(s_Sounds.size()) && static_cast<int>(s_PlayingVoices.size()) < MAX_PLAYING_VOICES)
	{
		const SLoadedSound& loaded = s_Sounds[sound];
		IXAudio2SourceVoice* pVoice = nullptr;

		if (SUCCEEDED(s_pXAudio->CreateSourceVoice(&pVoice, &loaded.m_Format, 0, MAX_PITCH)))
		{
			XAUDIO2_BUFFER buffer = {};
			buffer.AudioBytes = static_cast<UINT32>(loaded.m_Samples.size());
			buffer.pAudioData = loaded.m_Samples.data();
			buffer.Flags = XAUDIO2_END_OF_STREAM;

			pVoice->SetVolume(volume * gs_fMasterVolume);
			pVoice->SetFrequencyRatio(CLAMP(pitch, XAUDIO2_MIN_FREQ_RATIO, MAX_PITCH));
			pVoice->SubmitSourceBuffer(&buffer);
			pVoice->Start();

			s_PlayingVoices.push_back(pVoice);
		}
	}

	s_pLock->Release();
}
