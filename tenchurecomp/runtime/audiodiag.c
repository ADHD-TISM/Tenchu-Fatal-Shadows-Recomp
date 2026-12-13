/* Logs where the sound goes: the default output device, its volume and mute,
 * and this program's own volume/mute in the Windows volume mixer. Written for a
 * "no sound" report where the mixer and waveOut both worked. */
#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include "rt.h"

DEFINE_GUID(AD_CLSID_MMDeviceEnumerator, 0xBCDE0395, 0xE52F, 0x467C, 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E);
DEFINE_GUID(AD_IID_IMMDeviceEnumerator, 0xA95664D2, 0x9614, 0x4F35, 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6);
DEFINE_GUID(AD_IID_IAudioEndpointVolume, 0x5CDF2C82, 0x841E, 0x4546, 0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A);
DEFINE_GUID(AD_IID_IAudioSessionManager, 0xBFA971F1, 0x4D5E, 0x40BB, 0x93, 0x5E, 0x96, 0x70, 0x39, 0xBF, 0xBE, 0xE4);

/* fix_mute: unmute this program's own mixer entry (never the device) */
void audio_diag(int fix_mute) {
    int co = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL;
    if (FAILED(CoCreateInstance(&AD_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &AD_IID_IMMDeviceEnumerator, (void **)&en))) { LOG("audio: no device enumerator\n"); goto out; }
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev))) { LOG("audio: no default output device\n"); goto out; }
    IPropertyStore *ps = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps))) {
        PROPVARIANT v; PropVariantInit(&v);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) {
            char name[256]; WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, name, sizeof name, NULL, NULL);
            LOG("audio: default output device \"%s\"\n", name);
        }
        PropVariantClear(&v); IPropertyStore_Release(ps);
    }
    IAudioEndpointVolume *ev = NULL;
    if (SUCCEEDED(IMMDevice_Activate(dev, &AD_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&ev))) {
        float lv = 0; BOOL m = 0;
        IAudioEndpointVolume_GetMasterVolumeLevelScalar(ev, &lv); IAudioEndpointVolume_GetMute(ev, &m);
        LOG("audio: device volume %d%%%s\n", (int)(lv * 100 + 0.5f), m ? ", MUTED" : "");
        IAudioEndpointVolume_Release(ev);
    }
    IAudioSessionManager *sm = NULL; HRESULT hr;
    if (FAILED(hr = IMMDevice_Activate(dev, &AD_IID_IAudioSessionManager, CLSCTX_ALL, NULL, (void **)&sm))) LOG("audio: session manager failed %08lx\n",(unsigned long)hr);
    else {
        ISimpleAudioVolume *sv = NULL;
        if (FAILED(hr = IAudioSessionManager_GetSimpleAudioVolume(sm, NULL, FALSE, &sv))) LOG("audio: session volume failed %08lx\n",(unsigned long)hr);
        else {
            float lv = 0; BOOL m = 0;
            ISimpleAudioVolume_GetMasterVolume(sv, &lv); ISimpleAudioVolume_GetMute(sv, &m);
            LOG("audio: tenchu.exe mixer volume %d%%%s\n", (int)(lv * 100 + 0.5f), m ? ", MUTED" : "");
            if (m && fix_mute) { ISimpleAudioVolume_SetMute(sv, FALSE, NULL); LOG("audio: unmuted tenchu.exe in the mixer\n"); }
            ISimpleAudioVolume_Release(sv);
        }
        IAudioSessionManager_Release(sm);
    }
out:
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (co) CoUninitialize();
}
