#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
int main(int argc, char **argv) {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = MFStartup(MF_VERSION, 0);
    IMFAttributes *at; MFCreateAttributes(&at, 2);
    IMFAttributes_SetUINT32(at, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    WCHAR path[MAX_PATH]; MultiByteToWideChar(CP_ACP, 0, argv[1], -1, path, MAX_PATH);
    IMFSourceReader *r; hr = MFCreateSourceReaderFromURL(path, at, &r);
    printf("create %08lx\n", hr); if (FAILED(hr)) return 1;
    IMFMediaType *nt; hr = IMFSourceReader_GetNativeMediaType(r, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nt);
    GUID sub; IMFMediaType_GetGUID(nt, &MF_MT_SUBTYPE, &sub); printf("native sub %08lx '%.4s'\n", sub.Data1, (char*)&sub.Data1);
    IMFMediaType *mt; MFCreateMediaType(&mt);
    IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    hr = IMFSourceReader_SetCurrentMediaType(r, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt);
    printf("set RGB32 %08lx\n", hr);
    int frames = 0; LONGLONG ts = 0;
    for (;;) { DWORD fl; IMFSample *s = NULL;
        hr = IMFSourceReader_ReadSample(r, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &fl, &ts, &s);
        if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (s) { frames++; IMFSample_Release(s); } if (frames >= 50) break; }
    printf("frames %d last ts %.2fs hr %08lx\n", frames, ts / 1e7, hr);
    return 0;
}
