/* SPDX-License-Identifier: GPL-3.0-only */
/* Exercise WinMM and XAudio2 through Wine's actual mmdevapi driver. */
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <xaudio2.h>
#include <math.h>
#include <stdio.h>

static void CALLBACK completed(HWAVEOUT out, UINT message, DWORD_PTR context, DWORD_PTR param, DWORD_PTR unused)
{
    (void)out;
    (void)param;
    (void)unused;
    if (message == WOM_DONE) SetEvent((HANDLE)context);
}

int main(void)
{
    enum { rate = 48000, frames = rate / 4 };
    static short pcm[frames * 2];
    WAVEFORMATEX format = {WAVE_FORMAT_PCM, 2, rate, rate * 4, 4, 16, 0};
    WAVEHDR buffer = {.lpData = (LPSTR)pcm, .dwBufferLength = sizeof(pcm)};
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    HWAVEOUT out;
    if (!event || !waveOutGetNumDevs()) return 10;
    for (unsigned i = 0; i < frames; ++i) {
        double phase = 3.141592653589793 * i / rate;
        pcm[i * 2] = pcm[i * 2 + 1] = (short)(180 * sin(880 * phase) * sin(4 * phase) * sin(4 * phase));
    }
    if (waveOutOpen(&out, WAVE_MAPPER, &format, (DWORD_PTR)completed, (DWORD_PTR)event, CALLBACK_FUNCTION)) return 11;
    if (waveOutPrepareHeader(out, &buffer, sizeof(buffer))) return 12;
    if (waveOutWrite(out, &buffer, sizeof(buffer))) return 13;
    if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0 || !(buffer.dwFlags & WHDR_DONE)) return 14;
    if (waveOutUnprepareHeader(out, &buffer, sizeof(buffer)) || waveOutClose(out)) return 15;
    CloseHandle(event);
    puts("READY_WAVEOUT_OK");

    IXAudio2 *engine = NULL;
    IXAudio2MasteringVoice *master = NULL;
    IXAudio2SourceVoice *source = NULL;
    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) return 20;
    if (FAILED(XAudio2Create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR))) return 21;
    if (FAILED(IXAudio2_CreateMasteringVoice(engine, &master, 2, rate, 0, NULL, NULL, AudioCategory_GameEffects))) return 22;
    if (FAILED(IXAudio2_CreateSourceVoice(engine, &source, &format, 0, 2, NULL, NULL, NULL))) return 23;
    XAUDIO2_BUFFER submitted = {.Flags = XAUDIO2_END_OF_STREAM, .AudioBytes = sizeof(pcm), .pAudioData = (BYTE *)pcm};
    if (FAILED(IXAudio2SourceVoice_SubmitSourceBuffer(source, &submitted, NULL)) ||
        FAILED(IXAudio2SourceVoice_Start(source, 0, 0))) return 24;
    // Leave the mixer running past the last buffer. The server independently
    // verifies that the floating-point mix contains a signal.
    Sleep(1000);
    XAUDIO2_VOICE_STATE state = {0};
    IXAudio2SourceVoice_GetState(source, &state, 0);
    if (state.BuffersQueued) return 25;
    IXAudio2SourceVoice_DestroyVoice(source);
    IXAudio2MasteringVoice_DestroyVoice(master);
    IXAudio2_Release(engine);
    CoUninitialize();
    puts("READY_XAUDIO2_OK");
    return 0;
}
