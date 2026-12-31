// SPDX-License-Identifier: GPL-3.0-only
// Exercise the real spatial client against an in-memory endpoint.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// This Wine file normally targets Windows, where ULONG uses %lu.
#undef WINE_UNIX_LIB
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat"
#include "spatialaudio.c"
#pragma clang diagnostic pop

static UINT32 padding, requested;
static HRESULT status;
static int locked;

void WINAPI EnterCriticalSection( CRITICAL_SECTION *cs ) { assert( !locked++ ); }
void WINAPI LeaveCriticalSection( CRITICAL_SECTION *cs ) { assert( !--locked ); }

int __cdecl __wine_dbg_header( enum __wine_debug_class cls, struct __wine_debug_channel *channel, const char *function )
{
    return -1;
}

int __cdecl __wine_dbg_output( const char *message )
{
    return 0;
}

static HRESULT WINAPI get_padding( IAudioClient *client, UINT32 *count )
{
    assert( locked );
    *count = padding;
    return status;
}

static HRESULT WINAPI get_buffer( IAudioRenderClient *render, UINT32 count, BYTE **out )
{
    static float samples[557];
    assert( locked && !requested && count && count <= ARRAY_SIZE(samples) && count + padding <= 1672 );
    requested = count;
    *out = (BYTE *)samples;
    return S_OK;
}

static HRESULT WINAPI release_buffer( IAudioRenderClient *render, UINT32 count, DWORD flags )
{
    assert( locked && requested && requested == count && !flags );
    requested = 0;
    return S_OK;
}

int main(void)
{
    IAudioClientVtbl client_vtbl = {.GetCurrentPadding = get_padding};
    IAudioRenderClientVtbl render_vtbl = {.GetBuffer = get_buffer, .ReleaseBuffer = release_buffer};
    IAudioClient client = {&client_vtbl};
    IAudioRenderClient render = {&render_vtbl};
    SpatialAudioStreamImpl stream = {.client = &client, .render = &render, .period_frames = 557,
                                    .capacity_frames = 1672, .update_frames = ~0u};
    ISpatialAudioObjectRenderStream *iface = &stream.ISpatialAudioObjectRenderStream_iface;
    UINT32 dynamic, frames;

    list_init( &stream.objects );
    for (padding = 0; padding <= 1673; ++padding) {
        assert( SAORS_BeginUpdatingAudioObjects( iface, &dynamic, &frames ) == S_OK );
        assert( !locked && !dynamic && frames == requested );
        assert( frames == (padding >= 1672 ? 0 : min( 557, 1672 - padding )) );
        assert( SAORS_BeginUpdatingAudioObjects( iface, &dynamic, &frames ) == SPTLAUDCLNT_E_OUT_OF_ORDER );
        assert( SAORS_EndUpdatingAudioObjects( iface ) == S_OK && !requested && !locked );
    }
    status = AUDCLNT_E_DEVICE_INVALIDATED;
    assert( SAORS_BeginUpdatingAudioObjects( iface, &dynamic, &frames ) == status );
    assert( stream.update_frames == ~0u && !locked && !requested );
    puts("PASS spatial headroom, 1674 padding values, ordering and endpoint loss");
}
