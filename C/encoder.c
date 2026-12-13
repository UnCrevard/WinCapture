/*
 * encoder.c - Encodage Media Foundation (H.264 / HEVC, AAC) + capture audio
 *             système (WASAPI loopback) + microphone optionnel + rééchantillonnage
 *
 * Cycle de vie : chaque enregistrement possède sa propre session (REC alloué
 * sur le tas, publiée sous g_csRec) passée aux threads. Un thread bloqué dans
 * un appel pilote/MF ne partage plus d'état mutable avec l'enregistrement
 * suivant : la session abandonnée est fui de manière maîtrisée (l'ancien
 * partage global de `rc` pouvait au contraire corrompre l'enregistrement
 * suivant et laisser le bouton Rec inerte). Le thread UI ne bloque jamais :
 * rec_stop est non bloquant (arrêt différé au thread de démarrage) et un
 * watchdog UI abandonne un démarrage qui ne répond pas.
 */
#include "wincapture.h"

static const GUID MY_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID MY_IID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID MY_IID_IAudioClient         = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID MY_IID_IAudioCaptureClient  = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };
static const GUID MY_MFVideoFormat_HEVC       = { 0x43564548, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

#define JOIN_TIMEOUT_MS     15000   /* join des threads de capture */
#define FINALIZE_TIMEOUT_MS 15000   /* Finalize du sink writer */
#define STARTWD_TIMEOUT_MS  20000   /* watchdog du démarrage (UI) */
#define QUIT_WAIT_MS        8000    /* attente à la fermeture de l'appli */

static REC *g_rs;                          /* session publiée (sous g_csRec) */
static CRITICAL_SECTION g_csRec;
static INIT_ONCE g_csOnce = INIT_ONCE_STATIC_INIT;
static volatile LONG g_recGen;             /* incrémenté par le watchdog UI */
static volatile LONG g_stopReq;            /* arrêt demandé pendant le démarrage */
static volatile LONG g_starting;
static volatile LONG g_stopping;
static HANDLE g_stopDone;

static void rec_teardown(REC *s);

static BOOL CALLBACK cs_once(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_csRec);
    g_stopDone = CreateEventW(NULL, TRUE, TRUE, NULL);
    return TRUE;
}

void rec_init(void)
{
    InitOnceExecuteOnce(&g_csOnce, cs_once, NULL, NULL);
}

static REC *rec_swap_session(REC *ns)
{
    REC *old;
    InitOnceExecuteOnce(&g_csOnce, cs_once, NULL, NULL);
    EnterCriticalSection(&g_csRec);
    old = g_rs; g_rs = ns;
    LeaveCriticalSection(&g_csRec);
    return old;
}

static REC *rec_get(void)
{
    REC *s;
    InitOnceExecuteOnce(&g_csOnce, cs_once, NULL, NULL);
    EnterCriticalSection(&g_csRec);
    s = g_rs;
    LeaveCriticalSection(&g_csRec);
    return s;
}

BOOL rec_paused(void) { REC *s = rec_get(); return s ? s->paused : FALSE; }
int rec_w(void)       { REC *s = rec_get(); return s ? s->w : 0; }
int rec_h(void)       { REC *s = rec_get(); return s ? s->h : 0; }
BOOL rec_aonly(void)  { REC *s = rec_get(); return s ? s->aonly : FALSE; }

UINT64 raw100_s(REC *s)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (UINT64)(t.QuadPart - s->t0.QuadPart) * 10000000ULL / s->freq.QuadPart;
}

UINT64 now100_s(REC *s)
{
    UINT64 r = raw100_s(s);
    return s->paused ? s->pausedAt - s->pausedSum : r - s->pausedSum;
}

UINT64 raw100(void) { REC *s = rec_get(); return s ? raw100_s(s) : 0; }
UINT64 now100(void) { REC *s = rec_get(); return s ? now100_s(s) : 0; }

static void write_pcm(REC *s, const int16_t *pcm, UINT32 frames)
{
    DWORD bytes = frames * (DWORD)s->ach * 2u;
    IMFMediaBuffer *b = NULL; IMFSample *sp = NULL; BYTE *d = NULL;
    if (!frames) return;
    if (SUCCEEDED(MFCreateMemoryBuffer(bytes, &b)) && SUCCEEDED(IMFMediaBuffer_Lock(b, &d, NULL, NULL))) {
        if (pcm) memcpy(d, pcm, bytes); else memset(d, 0, bytes);
        IMFMediaBuffer_Unlock(b);
        IMFMediaBuffer_SetCurrentLength(b, bytes);
        if (SUCCEEDED(MFCreateSample(&sp))) {
            IMFSample_AddBuffer(sp, b);
            IMFSample_SetSampleTime(sp, (LONGLONG)(s->aframes * 10000000ULL / (UINT64)s->arate));
            IMFSample_SetSampleDuration(sp, (LONGLONG)((UINT64)frames * 10000000ULL / (UINT64)s->arate));
            IMFSinkWriter_WriteSample(s->sw, s->aidx, sp);
        }
    }
    REL(sp); REL(b);
    s->aframes += frames;
}

static float read_sample(const BYTE *data, UINT32 idx, int inCh, int ch, BOOL isFloat, BOOL silent)
{
    int c;
    if (silent) return 0.f;
    c = ch < inCh ? ch : 0;   /* mono -> dupliqué sur droite ; multicanal -> 2 premiers canaux */
    return isFloat ? ((const float *)data)[idx * inCh + c]
                   : ((const int16_t *)data)[idx * inCh + c] / 32768.0f;
}

/* Convertit et rééchantillonne un paquet WASAPI vers float entrelacé (outCh, outRate) */
static UINT32 convert_resample(const BYTE *data, UINT32 inFr, int inCh, int inRate, BOOL isFloat,
                               BOOL silent, float *out, UINT32 outCap, int outCh, int outRate, double *pos)
{
    UINT32 outFr = 0;
    double step;
    if (!inFr || !outCap) return 0;
    if (inRate == outRate) {
        UINT32 n = inFr < outCap ? inFr : outCap;
        for (UINT32 i = 0; i < n; i++)
            for (int c = 0; c < outCh; c++)
                out[i * outCh + c] = read_sample(data, i, inCh, c, isFloat, silent);
        return n;
    }
    step = (double)inRate / (double)outRate;
    while (*pos < (double)inFr && outFr < outCap) {
        UINT32 i0 = (UINT32)(*pos);
        UINT32 i1 = i0 + 1 < inFr ? i0 + 1 : i0;
        float frac = (float)(*pos - (double)i0);
        for (int c = 0; c < outCh; c++) {
            float a = read_sample(data, i0, inCh, c, isFloat, silent);
            float b = read_sample(data, i1, inCh, c, isFloat, silent);
            out[outFr * outCh + c] = a + (b - a) * frac;
        }
        outFr++;
        *pos += step;
    }
    *pos -= (double)inFr;
    if (*pos < 0.0) *pos = 0.0;
    return outFr;
}

DWORD WINAPI audio_thread(LPVOID p)
{
    REC *s = (REC *)p;
    float *sysF = NULL, *micF = NULL, *micRing = NULL;
    int16_t *pcm = NULL;
    UINT32 tmpCap = 0, pcmCap = 0;
    UINT32 ringCap = (UINT32)s->arate, ringHead = 0, ringTail = 0, ringLen = 0;
    double sysPos = 0.0, micPos = 0.0;

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (s->micCap) {
        micRing = (float *)calloc((size_t)ringCap * s->ach, sizeof(float));
        IAudioClient_Start(s->micAc);
    }
    if (s->cap) IAudioClient_Start(s->ac);

    do {
        UINT32 n = 0;
        /* 1) Drainer le microphone dans l'anneau float (ou directement en sortie si pas de loopback) */
        if (s->micCap) {
            while (SUCCEEDED(IAudioCaptureClient_GetNextPacketSize(s->micCap, &n)) && n) {
                BYTE *data; UINT32 fr, outFr; DWORD fl;
                if (FAILED(IAudioCaptureClient_GetBuffer(s->micCap, &data, &fr, &fl, NULL, NULL))) break;
                UINT32 needOut = (UINT32)((UINT64)fr * (UINT64)s->arate / (UINT64)s->micRate) + 16;
                if (needOut > tmpCap) {
                    sysF = (float *)realloc(sysF, (size_t)needOut * s->ach * sizeof(float));
                    micF = (float *)realloc(micF, (size_t)needOut * s->ach * sizeof(float));
                    tmpCap = needOut;
                }
                if (micF && !s->paused && now100_s(s) >= s->muteUntil) {
                    outFr = convert_resample(data, fr, s->micCh, s->micRate, s->micFloat,
                                             (fl & AUDCLNT_BUFFERFLAGS_SILENT) != 0,
                                             micF, tmpCap, s->ach, s->arate, &micPos);
                    if (s->cap && micRing) {
                        for (UINT32 i = 0; i < outFr; i++) {
                            if (ringLen == ringCap) {
                                ringHead = (ringHead + 1) % ringCap;
                                ringLen--;
                            }
                            for (int c = 0; c < s->ach; c++)
                                micRing[ringTail * s->ach + c] = micF[i * s->ach + c];
                            ringTail = (ringTail + 1) % ringCap;
                            ringLen++;
                        }
                    } else if (outFr) {
                        if (outFr > pcmCap) { pcm = (int16_t *)realloc(pcm, (size_t)outFr * s->ach * 2); if (pcm) pcmCap = outFr; }
                        if (pcm) {
                            for (UINT32 i = 0; i < outFr * (UINT32)s->ach; i++) {
                                float v = micF[i];
                                if (v > 1.f) v = 1.f; else if (v < -1.f) v = -1.f;
                                pcm[i] = (int16_t)(v * 32767.0f);
                            }
                            write_pcm(s, pcm, outFr);
                        }
                    }
                }
                IAudioCaptureClient_ReleaseBuffer(s->micCap, fr);
            }
        }

        /* 2) Drainer l'audio système (loopback) + mixer avec le micro */
        if (s->cap) {
            while (SUCCEEDED(IAudioCaptureClient_GetNextPacketSize(s->cap, &n)) && n) {
                BYTE *data; UINT32 fr, outFr; DWORD fl;
                if (FAILED(IAudioCaptureClient_GetBuffer(s->cap, &data, &fr, &fl, NULL, NULL))) break;
                UINT32 needOut = (UINT32)((UINT64)fr * (UINT64)s->arate / (UINT64)s->sysRate) + 16;
                if (needOut > tmpCap) {
                    sysF = (float *)realloc(sysF, (size_t)needOut * s->ach * sizeof(float));
                    micF = (float *)realloc(micF, (size_t)needOut * s->ach * sizeof(float));
                    tmpCap = needOut;
                }
                if (sysF && !s->paused && now100_s(s) >= s->muteUntil) {
                    outFr = convert_resample(data, fr, s->sysCh, s->sysRate, s->sysFloat,
                                             (fl & AUDCLNT_BUFFERFLAGS_SILENT) != 0,
                                             sysF, tmpCap, s->ach, s->arate, &sysPos);
                    if (outFr > pcmCap) { pcm = (int16_t *)realloc(pcm, (size_t)outFr * s->ach * 2); if (pcm) pcmCap = outFr; }
                    if (pcm && outFr) {
                        for (UINT32 i = 0; i < outFr; i++) {
                            BOOL haveMic = micRing && ringLen > 0;
                            for (int c = 0; c < s->ach; c++) {
                                float v = sysF[i * s->ach + c];
                                if (haveMic) v += micRing[ringHead * s->ach + c];
                                if (v > 1.f) v = 1.f; else if (v < -1.f) v = -1.f;
                                pcm[i * s->ach + c] = (int16_t)(v * 32767.0f);
                            }
                            if (haveMic) { ringHead = (ringHead + 1) % ringCap; ringLen--; }
                        }
                        write_pcm(s, pcm, outFr);
                    }
                }
                IAudioCaptureClient_ReleaseBuffer(s->cap, fr);
            }
        }

        /* 3) Combler les périodes de silence WASAPI (ou utiliser le micro en attente) */
        for (;;) {
            UINT64 expected = now100_s(s) * (UINT64)s->arate / 10000000ULL;
            UINT32 chunk;
            if (expected <= s->aframes + (UINT64)(s->arate / 10)) break;
            chunk = (UINT32)(expected - s->aframes);
            if (chunk > 4800) chunk = 4800;
            if (micRing && ringLen > 0) {
                if (chunk > pcmCap) { pcm = (int16_t *)realloc(pcm, (size_t)chunk * s->ach * 2); if (pcm) pcmCap = chunk; }
                if (pcm) {
                    for (UINT32 i = 0; i < chunk; i++) {
                        BOOL haveMic = ringLen > 0;
                        for (int c = 0; c < s->ach; c++) {
                            float v = haveMic ? micRing[ringHead * s->ach + c] : 0.f;
                            if (v > 1.f) v = 1.f; else if (v < -1.f) v = -1.f;
                            pcm[i * s->ach + c] = (int16_t)(v * 32767.0f);
                        }
                        if (haveMic) { ringHead = (ringHead + 1) % ringCap; ringLen--; }
                    }
                    write_pcm(s, pcm, chunk);
                } else {
                    write_pcm(s, NULL, chunk);
                }
            } else {
                write_pcm(s, NULL, chunk);
            }
        }
    } while (WaitForSingleObject(s->stopEv, 10) == WAIT_TIMEOUT);

    if (s->ac)    IAudioClient_Stop(s->ac);
    if (s->micAc) IAudioClient_Stop(s->micAc);
    free(sysF); free(micF); free(micRing); free(pcm);
    CoUninitialize();
    return 0;
}

void audio_close(REC *s)
{
    REL(s->cap); REL(s->ac);
    if (s->wfx) { CoTaskMemFree(s->wfx); s->wfx = NULL; }
    REL(s->micCap); REL(s->micAc);
    if (s->micWfx) { CoTaskMemFree(s->micWfx); s->micWfx = NULL; }
}

static BOOL open_endpoint(IMMDeviceEnumerator *en, EDataFlow flow, DWORD flags,
                          IAudioClient **pac, IAudioCaptureClient **pcap,
                          WAVEFORMATEX **pwfx, int *rate, int *ch, BOOL *isFloat)
{
    IMMDevice *dev = NULL; BOOL ok = FALSE;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, eConsole, &dev)) &&
        SUCCEEDED(IMMDevice_Activate(dev, &MY_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)pac)) &&
        SUCCEEDED(IAudioClient_GetMixFormat(*pac, pwfx)) &&
        ((*pwfx)->wBitsPerSample == 32 || (*pwfx)->wBitsPerSample == 16) &&
        SUCCEEDED(IAudioClient_Initialize(*pac, AUDCLNT_SHAREMODE_SHARED, flags, 10000000, 0, *pwfx, NULL)) &&
        SUCCEEDED(IAudioClient_GetService(*pac, &MY_IID_IAudioCaptureClient, (void **)pcap))) {
        *rate = (int)(*pwfx)->nSamplesPerSec;
        *ch = (*pwfx)->nChannels > 2 ? 2 : (*pwfx)->nChannels;
        *isFloat = (*pwfx)->wBitsPerSample == 32;
        ok = *rate >= 8000 && *ch >= 1;
    }
    REL(dev);
    if (!ok) {
        REL(*pcap); REL(*pac);
        if (*pwfx) { CoTaskMemFree(*pwfx); *pwfx = NULL; }
    }
    return ok;
}

BOOL audio_open(REC *s)
{
    IMMDeviceEnumerator *en = NULL;
    BOOL sysOk = FALSE, micOk = FALSE;
    if (FAILED(CoCreateInstance(&MY_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                &MY_IID_IMMDeviceEnumerator, (void **)&en))) return FALSE;
    if (g_cfg.audio)
        sysOk = open_endpoint(en, eRender, AUDCLNT_STREAMFLAGS_LOOPBACK,
                              &s->ac, &s->cap, &s->wfx, &s->sysRate, &s->sysCh, &s->sysFloat);
    if (g_cfg.mic)
        micOk = open_endpoint(en, eCapture, 0,
                              &s->micAc, &s->micCap, &s->micWfx, &s->micRate, &s->micCh, &s->micFloat);
    REL(en);
    if (!sysOk && !micOk) { audio_close(s); return FALSE; }
    {
        int baseRate = sysOk ? s->sysRate : s->micRate;
        int baseCh   = sysOk ? s->sysCh   : s->micCh;
        /* Media Foundation AAC n'accepte que 44.1 ou 48 kHz : tout autre taux est rééchantillonné en 48 kHz */
        s->arate = (baseRate == 44100 || baseRate == 48000) ? baseRate : 48000;
        s->ach   = baseCh;
        if (sysOk && micOk && s->micCh > s->ach) s->ach = 2;
    }
    return TRUE;
}

IMFMediaType *vtype(const GUID *sub, int w, int h, int fps, int kbps)
{
    IMFMediaType *t = NULL;
    if (FAILED(MFCreateMediaType(&t))) return NULL;
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, sub);
    if (kbps) IMFMediaType_SetUINT32(t, &MF_MT_AVG_BITRATE, kbps * 1000);
    IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, PACK(w, h));
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_RATE, PACK(fps, 1));
    IMFMediaType_SetUINT64(t, &MF_MT_PIXEL_ASPECT_RATIO, PACK(1, 1));
    return t;
}

static IMFMediaType *atype(REC *s, BOOL aac)
{
    IMFMediaType *t = NULL;
    int bps = aac ? g_cfg.akbps * 125 : s->arate * s->ach * 2;
    if (aac && s->ach == 1 && bps > 12000) bps = 12000;
    if (FAILED(MFCreateMediaType(&t))) return NULL;
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, aac ? &MFAudioFormat_AAC : &MFAudioFormat_PCM);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, s->arate);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, s->ach);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bps);
    if (aac) {
        IMFMediaType_SetUINT32(t, &MF_MT_AAC_PAYLOAD_TYPE, 0);
        IMFMediaType_SetUINT32(t, &MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    } else {
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT, s->ach * 2);
    }
    return t;
}

/* ICodecAPI : déclarée à la main (en-tête variable selon les SDK) */
typedef struct {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(void *);
    ULONG   (STDMETHODCALLTYPE *Release)(void *);
    HRESULT (STDMETHODCALLTYPE *IsSupported)(void *, const GUID *);
    HRESULT (STDMETHODCALLTYPE *IsModifiable)(void *, const GUID *);
    HRESULT (STDMETHODCALLTYPE *GetParameterRange)(void *, const GUID *, VARIANT *, VARIANT *, VARIANT *);
    HRESULT (STDMETHODCALLTYPE *GetParameterValues)(void *, const GUID *, VARIANT **, ULONG *);
    HRESULT (STDMETHODCALLTYPE *GetDefaultValue)(void *, const GUID *, VARIANT *);
    HRESULT (STDMETHODCALLTYPE *GetValue)(void *, const GUID *, VARIANT *);
    HRESULT (STDMETHODCALLTYPE *SetValue)(void *, const GUID *, VARIANT *);
} CAPIVTBL;

static const GUID MY_IID_ICodecAPI    = { 0x901DB4C7, 0x31CE, 0x41A2, { 0x85, 0xDC, 0x8F, 0xA0, 0xBF, 0x41, 0xB8, 0xDA } };
static const GUID MY_CAPI_RATECONTROL = { 0x1C0608E9, 0x370C, 0x4710, { 0x8A, 0x58, 0xCB, 0x61, 0x81, 0xC4, 0x24, 0x23 } };
static const GUID MY_CAPI_QUALITY     = { 0xFCBF57A3, 0x7EA5, 0x4B0C, { 0x96, 0x44, 0x69, 0xB4, 0x0C, 0x39, 0xC3, 0x91 } };
static const GUID MY_CAPI_ENCODEQP    = { 0x2CB5696B, 0x23FB, 0x4CE1, { 0xA0, 0xF9, 0xEF, 0x5B, 0x90, 0xFD, 0x55, 0xCA } };
static const GUID MY_CAPI_FRAMETYPEQP = { 0xAA70B610, 0xE03F, 0x450C, { 0xAD, 0x07, 0x07, 0x31, 0x4E, 0x63, 0x9C, 0xE7 } };
static const GUID MY_CAPI_MINQP       = { 0x0EE22C6A, 0xA37C, 0x4568, { 0xB5, 0xF1, 0x9D, 0x4C, 0x2B, 0x3A, 0xB8, 0x86 } };
static const GUID MY_CAPI_MAXQP       = { 0x3DAF6F66, 0xA6A7, 0x45E0, { 0xA8, 0xE5, 0xF2, 0x74, 0x3F, 0x46, 0xA3, 0xA2 } };

static BOOL capi_u4(void *ca, const GUID *key, ULONG val)
{
    VARIANT v; CAPIVTBL *vt = *(CAPIVTBL **)ca;
    VariantInit(&v); v.vt = VT_UI4; v.ulVal = val;
    return vt->SetValue(ca, key, &v) == S_OK;
}

static BOOL capi_u8(void *ca, const GUID *key, ULONGLONG val)
{
    VARIANT v; CAPIVTBL *vt = *(CAPIVTBL **)ca;
    VariantInit(&v); v.vt = VT_UI8; v.ullVal = val;
    return vt->SetValue(ca, key, &v) == S_OK;
}

static void apply_qp(REC *s)
{
    void *ca = NULL; CAPIVTBL *vt; BOOL ok = FALSE;
    int qi = g_cfg.qpI, qp = g_cfg.qpP, qb = g_cfg.qpB, lo, hi, avg;
    if (g_cfg.rcmode != 1) return;
    if (qi < 0) qi = 0; if (qi > 51) qi = 51;
    if (qp < 0) qp = 0; if (qp > 51) qp = 51;
    if (qb < 0) qb = 0; if (qb > 51) qb = 51;
    lo = qi < qp ? qi : qp; if (qb < lo) lo = qb;
    hi = qi > qp ? qi : qp; if (qb > hi) hi = qb;
    avg = (qi + qp + qb) / 3;

    if (FAILED(IMFSinkWriter_GetServiceForStream(s->sw, s->vidx, &GUID_NULL, &MY_IID_ICodecAPI, &ca)) || !ca) {
        balloon(T(S_QP_UNSUP_T), T(S_QP_UNSUP_M));
        return;
    }
    vt = *(CAPIVTBL **)ca;
    capi_u4(ca, &MY_CAPI_RATECONTROL, 3);
    ok = capi_u8(ca, &MY_CAPI_ENCODEQP, (ULONGLONG)qi | ((ULONGLONG)qp << 16) | ((ULONGLONG)qb << 32));
    if (!ok)
        ok = capi_u8(ca, &MY_CAPI_FRAMETYPEQP, (ULONGLONG)qi | ((ULONGLONG)qp << 16) | ((ULONGLONG)qb << 32));
    if (!ok) {
        BOOL a = capi_u4(ca, &MY_CAPI_MINQP, (ULONG)lo);
        BOOL b = capi_u4(ca, &MY_CAPI_MAXQP, (ULONG)hi);
        ok = a || b;
    }
    if (!ok)
        ok = capi_u4(ca, &MY_CAPI_QUALITY, (ULONG)(100 - avg * 100 / 51));
    if (!ok) {
        capi_u4(ca, &MY_CAPI_RATECONTROL, 2);
        balloon(T(S_QP_UNSUP_T), T(S_QP_UNSUP_M));
    }
    vt->Release(ca);
}

/* Niveau de qualité dérivé du débit configuré (2/4/8/16/32 Mb/s). */
static ULONG vfr_quality_level(void)
{
    switch (g_cfg.vkbps) {
        case 2:  return 60;
        case 4:  return 70;
        case 8:  return 80;
        case 16: return 88;
        default: return 95;
    }
}

/* VFR actif + débit cible (CBR) : le budget HRD est réparti sur l'écart
 * temporel entre frames éparses, donc chaque frame émise après une pause
 * reçoit un budget énorme (débit × écart). On bascule l'encodeur en
 * qualité constante ; repli : VBR non contraint. */
static void apply_vfr_rc(REC *s)
{
    void *ca = NULL; CAPIVTBL *vt;
    if (!s->vfr || g_cfg.rcmode == 1) return;
    if (FAILED(IMFSinkWriter_GetServiceForStream(s->sw, s->vidx, &GUID_NULL, &MY_IID_ICodecAPI, &ca)) || !ca) return;
    vt = *(CAPIVTBL **)ca;
    if (!capi_u4(ca, &MY_CAPI_RATECONTROL, 3) || !capi_u4(ca, &MY_CAPI_QUALITY, vfr_quality_level()))
        capi_u4(ca, &MY_CAPI_RATECONTROL, 2);
    vt->Release(ca);
}

/* Démarrage demandé : 1 = le prochain rec_start() enregistre le son seul.
 * Posé après réservation de g_starting, consommé par rec_start. */
static int g_aonlyNext;

HRESULT sink_open(REC *s, const WCHAR *path, int w, int h, BOOL gpuMode, void *d3dMgr)
{
    IMFAttributes *at = NULL; IMFMediaType *t = NULL; HRESULT hr;
    hr = MFCreateAttributes(&at, 4);
    if (FAILED(hr)) return hr;
    IMFAttributes_SetUINT32(at, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, 1);
    IMFAttributes_SetUINT32(at, &MF_SINK_WRITER_DISABLE_THROTTLING, 1);
    if (!s->aonly && g_cfg.container == 1) {
        /* Le muxeur MPEG-2 natif écrit le flux TS pendant l'enregistrement. */
        hr = IMFAttributes_SetGUID(at, &MF_TRANSCODE_CONTAINERTYPE, &MFTranscodeContainerType_MPEG2);
        if (FAILED(hr)) { REL(at); return hr; }
    }
    if (gpuMode && d3dMgr)
        IMFAttributes_SetUnknown(at, &MF_SINK_WRITER_D3D_MANAGER, (IUnknown *)d3dMgr);
    hr = MFCreateSinkWriterFromURL(path, NULL, at, &s->sw);
    REL(at);
    if (FAILED(hr) || s->aonly) return hr;

    t = vtype(g_cfg.vcodec ? &MY_MFVideoFormat_HEVC : &MFVideoFormat_H264, w, h, s->fps, g_cfg.vkbps);
    hr = t ? IMFSinkWriter_AddStream(s->sw, t, &s->vidx) : E_FAIL;
    REL(t);
    if (FAILED(hr)) return hr;

    t = vtype(gpuMode ? &MFVideoFormat_NV12 : &MFVideoFormat_RGB32, w, h, s->fps, 0);
    if (t && gpuMode) {
        IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    }
    hr = t ? IMFSinkWriter_SetInputMediaType(s->sw, s->vidx, t, NULL) : E_FAIL;
    REL(t);
    if (SUCCEEDED(hr)) { apply_qp(s); apply_vfr_rc(s); }
    return hr;
}

static void gpu_fallback_balloon(const WCHAR *stage)
{
    WCHAR fb[160];
    swprintf_s(fb, ARRAYSIZE(fb), L"%s (%s)", T(S_GPU_FB_M), stage);
    balloon(T(S_GPU_FB_T), fb);
}

void rec_start(void)
{
    REC *s, *old; RECT r; IMFMediaType *t = NULL; HRESULT hr;
    int w, h, w0 = 0, h0 = 0; BOOL useGpu = FALSE; LONG myGen = g_recGen;

    old = rec_swap_session(NULL);
    if (old) {
        /* Session proprement terminée : libérable. Sinon (abandon) des threads
         * parqués la référencent encore : fuite maîtrisée, on n'y touche plus. */
        if (old->clean) free(old);
    }
    s = (REC *)calloc(1, sizeof(REC));
    if (!s) { PostMessageW(g_main, WM_RECFAIL, 0, 0); return; }
    s->aonly = g_aonlyNext; g_aonlyNext = 0;

    if (s->aonly) {
        w = h = 0;
    } else {
        get_region(&r);
        w0 = w = (r.right - r.left) & ~1; h0 = h = (r.bottom - r.top) & ~1;
        if (w < 128 || h < 72) {
            free(s);
            MessageBoxW(g_main, T(S_TOO_SMALL), T(S_APP), MB_ICONWARNING);
            PostMessageW(g_main, WM_RECREADY, 0, 0);
            return;
        }
    }
    s->fps = g_cfg.fps; s->cursor = g_cfg.cursor; s->vfr = g_cfg.vfr; s->clicks = g_cfg.clicks;
    s->forceFrame = g_cfg.forceFrame;

    if (g_recGen != myGen) { free(s); return; }   /* abandonné avant toute ressource */
    if (!s->aonly && g_cfg.gpu) {
        if (gpu_init(s, &w, &h, s->fps)) useGpu = TRUE;
        else gpu_fallback_balloon(gpu_fail_stage());
    }
    s->w = w; s->h = h; s->gpu = useGpu;

    if (g_cfg.audio || g_cfg.mic) {
        if (audio_open(s)) s->hasAudio = TRUE;
        else balloon(T(S_AUDIO_T), T(S_AUDIO_M));
    }
    if (s->aonly && !s->hasAudio) {
        audio_close(s);
        balloon(T(S_AONLY_AUD_T), T(S_AONLY_AUD_M));
        free(s);
        PostMessageW(g_main, WM_RECREADY, 0, 0);
        return;
    }

    if (g_recGen != myGen) {   /* abandonné pendant gpu/audio : rien sur disque, démontage privé */
        if (s->stopEv) SetEvent(s->stopEv);
        rec_teardown(s);
        free(s);
        return;
    }

    make_path(!s->aonly, s->aonly ? L"m4a" : (g_cfg.container == 1 ? L"mpg" : L"mp4"), s->path);

    hr = sink_open(s, s->path, w, h, useGpu, useGpu ? (void *)s->gc.mgr : NULL);
    if (FAILED(hr) && useGpu) {
        REL(s->sw);
        gpu_free(s);
        useGpu = FALSE;
        w = w0; h = h0;
        s->w = w; s->h = h; s->gpu = FALSE;
        gpu_fallback_balloon(L"sink writer");
        hr = sink_open(s, s->path, w, h, FALSE, NULL);
    }
    if (FAILED(hr)) goto fail;

    if (s->hasAudio) {
        t = atype(s, TRUE);
        hr = t ? IMFSinkWriter_AddStream(s->sw, t, &s->aidx) : E_FAIL;
        REL(t);
        if (FAILED(hr)) goto fail;
        t = atype(s, FALSE);
        hr = t ? IMFSinkWriter_SetInputMediaType(s->sw, s->aidx, t, NULL) : E_FAIL;
        REL(t);
        if (FAILED(hr)) goto fail;
    }

    hr = IMFSinkWriter_BeginWriting(s->sw);
    if (FAILED(hr)) goto fail;

    QueryPerformanceFrequency(&s->freq);
    QueryPerformanceCounter(&s->t0);
    s->muteUntil = sound_len100(g_cfg.soundRec, g_soundRecPath);
    play_rec_sound();
    s->stopEv = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s->aonly)
        s->vth = CreateThread(NULL, 0, s->gpu ? video_thread_gpu : video_thread, s, 0, NULL);
    if (s->hasAudio) s->ath = CreateThread(NULL, 0, audio_thread, s, 0, NULL);

    /* Point d'engagement : publier la session seulement si le cycle n'a pas
     * été abandonné entre-temps par le watchdog. Sinon, démontage immédiat
     * de cette session privée sans toucher aux globals. */
    if (g_recGen != myGen) {
        if (s->stopEv) SetEvent(s->stopEv);
        rec_teardown(s);
        free(s);
        return;
    }
    rec_swap_session(s);
    g_rec = TRUE;
    PostMessageW(g_main, WM_RECREADY, 0, 0);
    return;

fail:
    REL(s->sw);
    gpu_free(s);
    audio_close(s);
    if (s->stopEv) CloseHandle(s->stopEv);
    DeleteFileW(s->path);
    free(s);
    if (g_recGen == myGen)          /* un cycle abandonné ne notifie pas */
        PostMessageW(g_main, WM_RECFAIL, 0, 0);
}

/* Finalize sur un thread auxiliaire : s'il se bloque, le stop thread attend
 * une durée bornée puis abandonne (fuite maîtrisée, l'auxiliaire garde la
 * référence du writer — jamais de use-after-free). */
static DWORD WINAPI finalize_th(LPVOID p)
{
    IMFSinkWriter_Finalize((IMFSinkWriter *)p);
    return 0;
}

/* Démontage d'une session (thread worker). Ne touche à aucun global d'état :
 * sûr même si la session a été abandonnée. En cas de blocage (thread de
 * capture ou Finalize), fuite maîtrisée et signalisation à l'utilisateur. */
static void rec_teardown(REC *s)
{
    HANDLE h[2]; int n = 0; int i;
    if (s->vth) h[n++] = s->vth;
    if (s->ath) h[n++] = s->ath;
    if (n > 0 && WaitForMultipleObjects(n, h, TRUE, JOIN_TIMEOUT_MS) == WAIT_TIMEOUT) {
        for (i = 0; i < n; i++) CloseHandle(h[i]);
        s->vth = s->ath = NULL;
        s->clean = FALSE;
        balloon(T(S_STUCK_STOP_T), T(S_STUCK_STOP_M));
        return;
    }
    for (i = 0; i < n; i++) CloseHandle(h[i]);
    s->vth = s->ath = NULL;
    play_rec_sound();
    if (s->sw) {
        HANDLE ft = CreateThread(NULL, 0, finalize_th, s->sw, 0, NULL);
        if (ft) {
            if (WaitForSingleObject(ft, FINALIZE_TIMEOUT_MS) == WAIT_TIMEOUT) {
                CloseHandle(ft);
                s->sw = NULL;
                s->clean = FALSE;
                balloon(T(S_STUCK_STOP_T), T(S_STUCK_STOP_M));
                return;
            }
            CloseHandle(ft);
        } else {
            IMFSinkWriter_Finalize(s->sw);
        }
        REL(s->sw);
        s->sw = NULL;
    }
    gpu_free(s);
    audio_close(s);
    if (s->stopEv) { CloseHandle(s->stopEv); s->stopEv = NULL; }
    s->clean = TRUE;
}

static void rec_finish(REC *s)
{
    rec_teardown(s);
    if (s->clean)
        wcsncpy_s(g_lastFile, ARRAYSIZE(g_lastFile), s->path, _TRUNCATE);
    InterlockedExchange(&g_stopping, 0);
    if (g_stopDone) SetEvent(g_stopDone);
    PostMessageW(g_main, WM_RECREADY, 0, 0);
}

static DWORD WINAPI rec_stop_thread(LPVOID p)
{
    rec_finish((REC *)p);
    return 0;
}

/* Non bloquant, n'importe quel thread (UI incluse). Si un démarrage est en
 * cours, l'arrêt est différé : le thread de démarrage l'exécutera lui-même. */
void rec_stop(void)
{
    REC *s = rec_get();
    HANDLE th;
    if (s && g_rec) {
        SetEvent(s->stopEv);
        g_rec = FALSE;
        if (InterlockedExchange(&g_stopping, 1)) return;
        if (g_stopDone) ResetEvent(g_stopDone);
        th = CreateThread(NULL, 0, rec_stop_thread, s, 0, NULL);
        if (th) CloseHandle(th);
        else rec_finish(s);
        PostMessageW(g_main, WM_RECREADY, 0, 0);
        return;
    }
    if (g_starting) InterlockedExchange(&g_stopReq, 1);
}

void rec_stop_wait(void)
{
    if (g_stopDone) WaitForSingleObject(g_stopDone, QUIT_WAIT_MS);
}

void rec_pause_toggle(void)
{
    REC *s = rec_get();
    if (!s || !g_rec) return;
    if (!s->paused) { s->pausedAt = raw100_s(s); s->paused = TRUE; }
    else            { s->pausedSum += raw100_s(s) - s->pausedAt; s->paused = FALSE; }
    ui_repaint();
    InvalidateRect(GetDlgItem(g_main, ID_PAUSE), NULL, TRUE);
    update_title();
}

/* Watchdog UI : le démarrage ne répond toujours pas après le délai -> abandon
 * maîtrisé. Le thread de démarrage (parqué dans un appel pilote/MF) détectera
 * le changement de génération à ses points de contrôle et démontera sa session
 * privée sans toucher aux globals. */
void rec_start_watchdog(void)
{
    if (!g_starting) { KillTimer(g_main, TIMER_STARTWD); return; }
    KillTimer(g_main, TIMER_STARTWD);
    InterlockedIncrement(&g_recGen);
    InterlockedExchange(&g_starting, 0);
    balloon(T(S_STUCK_START_T), T(S_STUCK_START_M));
    ui_update();
}

static DWORD WINAPI rec_start_thread(LPVOID unused)
{
    (void)unused;
    if (g_stopDone) ResetEvent(g_stopDone);
    rec_start();
    InterlockedExchange(&g_starting, 0);
    KillTimer(g_main, TIMER_STARTWD);
    if (g_stopDone) SetEvent(g_stopDone);
    if (InterlockedExchange(&g_stopReq, 0) && g_rec) rec_stop();
    return 0;
}

static void toggle_rec_impl(BOOL aonly)
{
    RECT r; int w, h; HANDLE th;
    if (g_rec) { rec_stop(); return; }
    if (g_stopping || g_starting) return;
    if (!aonly) {
        get_region(&r);
        w = (r.right - r.left) & ~1; h = (r.bottom - r.top) & ~1;
        if (w < 128 || h < 72) {
            MessageBoxW(g_main, T(S_TOO_SMALL), T(S_APP), MB_ICONWARNING);
            return;
        }
    }
    if (InterlockedCompareExchange(&g_starting, 1, 0)) return;
    g_aonlyNext = aonly ? 1 : 0;
    InterlockedExchange(&g_stopReq, 0);
    rec_init();
    th = CreateThread(NULL, 0, rec_start_thread, NULL, 0, NULL);
    if (th) {
        CloseHandle(th);
        SetTimer(g_main, TIMER_STARTWD, STARTWD_TIMEOUT_MS, NULL);
    } else {
        InterlockedExchange(&g_starting, 0);
        rec_start();
    }
    ui_update();
}

void toggle_rec(void)       { toggle_rec_impl(FALSE); }
void toggle_rec_audio(void) { toggle_rec_impl(TRUE); }

BOOL rec_busy(void)
{
    return g_starting != 0 || g_stopping != 0;
}
