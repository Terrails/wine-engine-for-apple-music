/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Lyrics of a song: IPlayer.GetLyricsAsync(ContentDescriptor, LyricsSource) (slot 50) and ILyricsInfo.
 * ReportLyricsAsync (51) is never called: it only feeds the app's display metrics. */
#include "lyrics.h"
#include "player.h"

static const GUID IID_IContentDescriptorDriven = {0x0db3eb30,0xb156,0x5201,{0xac,0x4a,0x13,0x26,0x64,0x8c,0x30,0x7b}};
static const GUID IID_ICDStatics = {0xb747953e,0x2ef9,0x5270,{0x84,0x48,0x42,0xdc,0x51,0xdd,0x06,0x09}};
static const GUID IID_ILyricsInfo = {0x8dc3ca60,0xb650,0x5649,{0xb9,0x01,0xd1,0x52,0xb6,0xc1,0x10,0xf4}};

/* the ContentDescriptor of a catalogue song: new reference, or NULL */
static void *descriptor_of_song(const char *song)
{
    void *cst = get_statics(L"AMP.Services.CommonModels.ContentDescriptor", &IID_ICDStatics);
    void *vec = NULL, *cd = NULL; UINT32 n = 0; WCHAR json[128]; HSTRING in;
    if (!cst) return NULL;
    swprintf(json, ARRAY_SIZE(json), L"[{\"kind\":\"song\",\"identifiers\":{\"storeAdamID\":\"%hs\"}}]", song);
    in = hs(json);
    ((HRESULT (WINAPI *)(void *, HSTRING, void **))VT(cst)[7])(cst, in, &vec);   /* DeserializeContentDescriptors */
    WindowsDeleteString(in);
    if (vec) CALL1(vec, 7, &n);                                                  /* Size */
    if (vec && n) ((HRESULT (WINAPI *)(void *, UINT32, void **))VT(vec)[6])(vec, 0, &cd);   /* GetAt */
    if (vec) IUnknown_Release((IUnknown *)vec);
    IUnknown_Release((IUnknown *)cst);
    return cd;
}

/* the ContentDescriptor of the now playing item, or NULL */
static void *descriptor_of_playing(void)
{
    void *player = get_player(), *cdd = NULL, *cd = NULL; IUnknown *item = NULL;
    if (!player) return NULL;
    CALL1(player, 6, &item);                                   /* NowPlayingItem */
    if (item && SUCCEEDED(IUnknown_QueryInterface(item, &IID_IContentDescriptorDriven, &cdd)))
    {
        CALL1(cdd, 6, &cd);                                    /* ContentDescriptor */
        IUnknown_Release((IUnknown *)cdd);
    }
    if (item) IUnknown_Release(item);
    return cd;
}

HRESULT lyrics_get(const char *song, struct lyrics *out)
{
    void *player = get_player(), *cd, *op = NULL, *res = NULL, *info = NULL; HRESULT hr;
    memset(out, 0, sizeof(*out));
    if (!player) return E_FAIL;
    cd = song && song[0] ? descriptor_of_song(song) : descriptor_of_playing();
    if (!cd) return song && song[0] ? E_INVALIDARG : S_FALSE;
    hr = ((HRESULT (WINAPI *)(void *, void *, INT32, void **))VT(player)[50])(player, cd, 0 /* LyricsSource.Any */, &op);
    IUnknown_Release((IUnknown *)cd);
    if (FAILED(hr) || !op) return FAILED(hr) ? hr : E_FAIL;
    out->st = await_async(op, 20, 250, &out->err);             /* 5 s */
    if (out->st == 1 && SUCCEEDED(CALL1(op, 8, &res)) && res)  /* GetResults */
    {
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)res, &IID_ILyricsInfo, &info)))
        {
            HSTRING text = NULL;
            CALL1(info, 6, &out->state);                       /* LyricsState */
            CALL1(info, 15, &out->language);                   /* GetLanguage */
            if (out->state == LYRICS_TTML) CALL1(info, 14, &text);          /* GetTTML */
            else if (out->state == LYRICS_STATIC) CALL1(info, 13, &text);   /* GetStaticLyrics */
            if (text) { out->text = ws_dup(text); WindowsDeleteString(text); }
            IUnknown_Release((IUnknown *)info);
        }
        IUnknown_Release((IUnknown *)res);
    }
    IUnknown_Release((IUnknown *)op);
    return S_OK;
}

void lyrics_free(struct lyrics *l)
{
    WindowsDeleteString(l->language);
    free(l->text);
    memset(l, 0, sizeof(*l));
}
