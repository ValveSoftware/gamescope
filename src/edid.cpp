#include "edid.h"

#include "backend.h"
#include "log.hpp"
#include "hdmi.h"

#include <algorithm>
#include <cassert>
#include <climits>
#include <cstring>
#include <cstdlib>

extern "C"
{
#include "libdisplay-info/info.h"
#include "libdisplay-info/edid.h"
#include "libdisplay-info/cta.h"
}

static LogScope edid_log("edid");

namespace gamescope
{
    static constexpr uint32_t EDID_MAX_BLOCK_COUNT = 256;
    static constexpr uint32_t EDID_BLOCK_SIZE = 128;
    static constexpr uint32_t EDID_MAX_STANDARD_TIMING_COUNT = 8;
    static constexpr uint32_t EDID_BYTE_DESCRIPTOR_COUNT = 4;
    static constexpr uint32_t EDID_BYTE_DESCRIPTOR_SIZE = 18;
    static constexpr uint32_t EDID_MAX_DESCRIPTOR_STANDARD_TIMING_COUNT = 6;
    static constexpr uint32_t EDID_MAX_DESCRIPTOR_COLOR_POINT_COUNT = 2;
    static constexpr uint32_t EDID_MAX_DESCRIPTOR_ESTABLISHED_TIMING_III_COUNT = 44;
    static constexpr uint32_t EDID_MAX_DESCRIPTOR_CVT_TIMING_CODES_COUNT = 4;

    static inline uint8_t get_bit_range(uint8_t val, size_t high, size_t low)
    {
        size_t n;
        uint8_t bitmask;

        assert(high <= 7 && high >= low);

        n = high - low + 1;
        bitmask = (uint8_t) ((1 << n) - 1);
        return (uint8_t) (val >> low) & bitmask;
    }

    static inline void set_bit_range(uint8_t *val, size_t high, size_t low, uint8_t bits)
    {
        size_t n;
        uint8_t bitmask;

        assert(high <= 7 && high >= low);

        n = high - low + 1;
        bitmask = (uint8_t) ((1 << n) - 1);
        assert((bits & ~bitmask) == 0);

        *val &= ~(bitmask << low);
        *val |= (uint8_t)(bits << low);
    }


    static inline void patch_edid_checksum(uint8_t* block)
    {
        uint8_t sum = 0;
        for (uint32_t i = 0; i < EDID_BLOCK_SIZE - 1; i++)
            sum += block[i];

        uint8_t checksum = uint32_t(256) - uint32_t(sum);

        block[127] = checksum;
    }

    static uint8_t encode_max_luminance(float nits)
    {
        if (nits == 0.0f)
            return 0;

        return ceilf((logf(nits / 50.0f) / logf(2.0f)) * 32.0f);
    }

    static constexpr int CTA_HEADER_SIZE = 4;
    static constexpr uint8_t CTA_DATA_BLOCK_TAG_EXTENDED = 7;
    static constexpr uint8_t CTA_EXTENDED_TAG_HDR_STATIC_METADATA = 6;

    static bool cta_find_hdr_block( const uint8_t *ext, int *pHdrBlock )
    {
        const int nDtdStart = ext[2];
        if ( nDtdStart < CTA_HEADER_SIZE || nDtdStart >= int( EDID_BLOCK_SIZE ) )
            return false;

        *pHdrBlock = -1;
        int nOffset = CTA_HEADER_SIZE;
        while ( nOffset < nDtdStart )
        {
            const int nSize = get_bit_range( ext[nOffset], 4, 0 );
            if ( nOffset + 1 + nSize > nDtdStart )
                return false;

            if ( *pHdrBlock < 0 && nSize >= 1 &&
                 get_bit_range( ext[nOffset], 7, 5 ) == CTA_DATA_BLOCK_TAG_EXTENDED &&
                 ext[nOffset + 1] == CTA_EXTENDED_TAG_HDR_STATIC_METADATA )
                *pHdrBlock = nOffset;

            nOffset += 1 + nSize;
        }
        return true;
    }

    static bool cta_make_room( uint8_t *ext, int nPos, int nDelta )
    {
        const int nDtdStart = ext[2];
        int nEnd = nDtdStart;
        while ( nEnd + int( EDID_BYTE_DESCRIPTOR_SIZE ) <= int( EDID_BLOCK_SIZE ) - 1 && ( ext[nEnd] || ext[nEnd + 1] ) )
            nEnd += EDID_BYTE_DESCRIPTOR_SIZE;

        if ( nEnd + nDelta > int( EDID_BLOCK_SIZE ) - 1 )
            return false;
        for ( int i = nEnd; i < int( EDID_BLOCK_SIZE ) - 1; i++ )
        {
            if ( ext[i] )
                return false;
        }

        memmove( &ext[nPos + nDelta], &ext[nPos], nEnd - nPos );
        ext[2] = uint8_t( nDtdStart + nDelta );
        return true;
    }

    static bool hdr_static_metadata_reads_back( std::span<const uint8_t> edid, std::span<const uint8_t> payload )
    {
        di_info *pInfo = di_info_parse_edid( edid.data(), edid.size() );
        if ( !pInfo )
            return false;

        auto decode = []( uint8_t uRaw ) { return uRaw ? 50.0f * powf( 2.0f, uRaw / 32.0f ) : 0.0f; };
        const di_hdr_static_metadata *pHdr = di_info_get_hdr_static_metadata( pInfo );
        const bool bMatches = pHdr->pq &&
            fabsf( pHdr->desired_content_max_luminance - decode( payload[2] ) ) < 0.5f &&
            fabsf( pHdr->desired_content_max_frame_avg_luminance - decode( payload[3] ) ) < 0.5f;

        di_info_destroy( pInfo );
        return bMatches;
    }

    static bool cta_write_hdr_block( uint8_t *ext, int nHdrBlock, std::span<const uint8_t> payload )
    {
        const int nNeeded = int( payload.size() ) + 1;
        if ( nHdrBlock < 0 )
        {
            nHdrBlock = ext[2];
            if ( !cta_make_room( ext, nHdrBlock, 1 + nNeeded ) )
                return false;
            ext[nHdrBlock] = 0;
            set_bit_range( &ext[nHdrBlock], 7, 5, CTA_DATA_BLOCK_TAG_EXTENDED );
            set_bit_range( &ext[nHdrBlock], 4, 0, nNeeded );
            ext[nHdrBlock + 1] = CTA_EXTENDED_TAG_HDR_STATIC_METADATA;
        }
        else
        {
            const int nSize = get_bit_range( ext[nHdrBlock], 4, 0 );
            if ( nSize < nNeeded )
            {
                if ( !cta_make_room( ext, nHdrBlock + 1 + nSize, nNeeded - nSize ) )
                    return false;
                set_bit_range( &ext[nHdrBlock], 4, 0, nNeeded );
            }
        }

        memcpy( &ext[nHdrBlock + 2], payload.data(), payload.size() );
        patch_edid_checksum( ext );
        return true;
    }

    std::optional<std::vector<uint8_t>> PatchEdid( std::span<const uint8_t> pEdid, const BackendConnectorHDRInfo &hdrInfo, bool bRotate )
    {
        // A zero length indicates that the edid parsing failed.
        if ( pEdid.empty() )
            return std::nullopt;

        std::vector<uint8_t> edid( pEdid.begin(), pEdid.end() );

        if ( bRotate )
        {
            // Patch width, height.
            edid_log.infof("Patching dims %ux%u -> %ux%u", edid[0x15], edid[0x16], edid[0x16], edid[0x15]);
            std::swap(edid[0x15], edid[0x16]);

            for (uint32_t i = 0; i < EDID_BYTE_DESCRIPTOR_COUNT; i++)
            {
                uint8_t *byte_desc_data = &edid[0x36 + i * EDID_BYTE_DESCRIPTOR_SIZE];
                if (byte_desc_data[0] || byte_desc_data[1])
                {
                    uint32_t horiz = (get_bit_range(byte_desc_data[4], 7, 4) << 8) | byte_desc_data[2];
                    uint32_t vert  = (get_bit_range(byte_desc_data[7], 7, 4) << 8) | byte_desc_data[5];
                    edid_log.infof("Patching res %ux%u -> %ux%u", horiz, vert, vert, horiz);
                    std::swap(byte_desc_data[4], byte_desc_data[7]);
                    std::swap(byte_desc_data[2], byte_desc_data[5]);
                    break;
                }
            }

            patch_edid_checksum(&edid[0]);
        }

        // If we are debugging HDR support lazily on a regular Deck,
        // just hotpatch the edid for the game so we get values we want as if we had
        // an external display attached.
        // (Allows for debugging undocked fallback without undocking/redocking)
        if ( !hdrInfo.ShouldPatchEDID() )
            return bRotate ? std::optional( edid ) : std::nullopt;

        // TODO: Allow for override of min luminance
#if 0
        float flMaxPeakLuminance = g_ColorMgmt.pending.hdrTonemapDisplayMetadata.BIsValid() ? 
            g_ColorMgmt.pending.hdrTonemapDisplayMetadata.flWhitePointNits :
            g_ColorMgmt.pending.flInternalDisplayBrightness;
#endif
        // TODO(JoshA): Need to resolve flInternalDisplayBrightness vs new connector hdrinfo mechanism.

        edid_log.infof("[edid] Patching HDR static metadata:\n"
            "    - Max peak luminance = %u nits\n"
            "    - Max frame average luminance = %u nits",
            hdrInfo.uMaxContentLightLevel, hdrInfo.uMaxFrameAverageLuminance );
        const uint8_t new_hdr_static_metadata_block[]
        {
            (1 << HDMI_EOTF_SDR) | (1 << HDMI_EOTF_TRADITIONAL_HDR) | (1 << HDMI_EOTF_ST2084), /* supported eotfs */
            1, /* type 1 */
            encode_max_luminance( float( hdrInfo.uMaxContentLightLevel ) ), /* desired content max peak luminance */
            encode_max_luminance( float( hdrInfo.uMaxFrameAverageLuminance ) ), /* desired content max frame avg luminance */
            0, /* desired content min luminance -- 0 is technically "undefined" */
        };

        // libdisplay-info does not honor HF-EEODB.
        const size_t uExtCount = std::min<size_t>( edid.size() / EDID_BLOCK_SIZE - 1, edid[0x7E] );
        std::vector<uint8_t> patched = edid;
        uint8_t *pHdrExt = nullptr;
        int nHdrBlock = -1;
        for ( size_t i = 1; i <= uExtCount; i++ )
        {
            uint8_t *ext = &patched[EDID_BLOCK_SIZE * i];
            int nBlock;
            if ( ext[0] != DI_EDID_EXT_CEA || !cta_find_hdr_block( ext, &nBlock ) )
                continue;

            if ( nBlock >= 0 || !pHdrExt )
            {
                pHdrExt = ext;
                nHdrBlock = nBlock;
            }
            if ( nBlock >= 0 )
                break;
        }

        if ( !pHdrExt )
        {
            edid_log.infof( "No CTA extension to patch HDR static metadata into" );
            return edid;
        }
        if ( !cta_write_hdr_block( pHdrExt, nHdrBlock, new_hdr_static_metadata_block ) )
        {
            edid_log.infof( "No room for HDR static metadata in the CTA extension, leaving it unpatched" );
            return edid;
        }
        // Games read the first HDR static metadata block libdisplay-info finds, which can be in DisplayID 2.
        if ( !hdr_static_metadata_reads_back( patched, new_hdr_static_metadata_block ) )
        {
            edid_log.infof( "libdisplay-info reads another HDR static metadata block, leaving it unpatched" );
            return edid;
        }

        return patched;
    }

    const char *GetPatchedEdidPath()
    {
        const char *pszPatchedEdidPath = getenv( "GAMESCOPE_PATCHED_EDID_FILE" );
        if ( !pszPatchedEdidPath || !*pszPatchedEdidPath )
            return nullptr;

        return pszPatchedEdidPath;
    }

    void WritePatchedEdid( std::span<const uint8_t> pEdid, const BackendConnectorHDRInfo &hdrInfo, bool bRotate )
    {
        const char *pszPatchedEdidPath = GetPatchedEdidPath();
        if ( !pszPatchedEdidPath )
            return;

        std::span<const uint8_t> pEdidToWrite = pEdid;

        auto oPatchedEdid = PatchEdid( pEdid, hdrInfo, bRotate );
        if ( oPatchedEdid )
            pEdidToWrite = std::span<const uint8_t>{ oPatchedEdid->begin(), oPatchedEdid->end() };

        char szTmpFilename[PATH_MAX];
        snprintf( szTmpFilename, sizeof( szTmpFilename ), "%s.tmp", pszPatchedEdidPath );

        FILE *pFile = fopen( szTmpFilename, "wb" );
        if ( !pFile )
        {
            edid_log.errorf( "Couldn't open file: %s", szTmpFilename );
            return;
        }

        fwrite( pEdidToWrite.data(), 1, pEdidToWrite.size(), pFile );
        fflush( pFile );
        fclose( pFile );

        // Flip it over.
        rename( szTmpFilename, pszPatchedEdidPath );
        edid_log.infof( "Wrote new edid to: %s", pszPatchedEdidPath );
    }

    // From gamescope_base_edid.bin
    // Fake little thing we can patch.
    // It has one modeline of 90Hz, like Deck OLED.
    static constexpr uint8_t s_GamescopeBaseEdid[] =
    {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x1a, 0x47, 0x69, 0x69,
        0x38, 0xf4, 0x01, 0x00, 0xff, 0x20, 0x01, 0x04, 0xa5, 0x0a, 0x10, 0x78,
        0x17, 0x3c, 0x71, 0xae, 0x51, 0x3c, 0xb9, 0x23, 0x0c, 0x50, 0x54, 0x00,
        0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x08, 0x34, 0x20, 0x48, 0x31, 0x00,
        0x20, 0x50, 0x14, 0x08, 0x91, 0x40, 0x64, 0xa0, 0x00, 0x00, 0x00, 0x1e,
        0x00, 0x00, 0x00, 0xfc, 0x00, 0x47, 0x61, 0x6d, 0x65, 0x73, 0x63, 0x6f,
        0x70, 0x65, 0x0a, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x2d,
        0x5a, 0x76, 0x77, 0x0e, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
        0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x03, 0x00, 0x00,
        0xe6, 0x06, 0x01, 0x01, 0x6a, 0x6a, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x36
    };
    std::vector<uint8_t> GenerateSimpleEdid( uint32_t uWidth, uint32_t uHeight )
    {
        uWidth  = std::min<uint32_t>( uWidth,  3840 );
        uHeight = std::min<uint32_t>( uHeight, 3840 );

        // Does not patch refresh, nothing has cared about this yet.
        std::vector<uint8_t> edid( s_GamescopeBaseEdid, s_GamescopeBaseEdid + std::size( s_GamescopeBaseEdid ) );

        for (uint32_t i = 0; i < EDID_BYTE_DESCRIPTOR_COUNT; i++)
        {
            uint8_t *byte_desc_data = &edid[0x36 + i * EDID_BYTE_DESCRIPTOR_SIZE];
            if (byte_desc_data[0] || byte_desc_data[1])
            {
                uint32_t oldHoriz = (get_bit_range(byte_desc_data[4], 7, 4) << 8) | byte_desc_data[2];
                uint32_t oldVert  = (get_bit_range(byte_desc_data[7], 7, 4) << 8) | byte_desc_data[5];

                set_bit_range( &byte_desc_data[4], 7, 4, ( uWidth >> 8 ) & 0xff );
                byte_desc_data[2] = uWidth & 0xff;

                set_bit_range( &byte_desc_data[7], 7, 4, ( uHeight >> 8 ) & 0xff );
                byte_desc_data[5] = uHeight & 0xff;

                uint32_t horiz = (get_bit_range(byte_desc_data[4], 7, 4) << 8) | byte_desc_data[2];
                uint32_t vert  = (get_bit_range(byte_desc_data[7], 7, 4) << 8) | byte_desc_data[5];
                edid_log.infof( "Patching res %ux%u -> %ux%u", oldHoriz, oldVert, horiz, vert );
                break;
            }
        }

        patch_edid_checksum(&edid[0]);

        return edid;
    }

    const char *EnsureVirtualEdid()
    {
        const char *pszPatchedEdidPath = GetPatchedEdidPath();
        if ( !pszPatchedEdidPath )
            return nullptr;

        FILE *pFile = fopen( pszPatchedEdidPath, "rb" );
        if ( !pFile )
            return nullptr;

        uint8_t edid[4096];
        size_t ulSize = fread( edid, 1, sizeof( edid ), pFile );
        fclose( pFile );
        if ( ulSize < 128 || ulSize % 128 != 0 )
            return nullptr;

        // Gamescope's own vendor, product and serial identity, the last display's timings and HDR block stay.
        memcpy( &edid[8], &s_GamescopeBaseEdid[8], 8 );

        for ( uint32_t i = 0; i < EDID_BYTE_DESCRIPTOR_COUNT; i++ )
        {
            uint8_t *pDesc = &edid[0x36 + i * EDID_BYTE_DESCRIPTOR_SIZE];
            if ( pDesc[0] == 0 && pDesc[1] == 0 && pDesc[3] == 0xfc )
                memcpy( &pDesc[5], "VirtualScreen", 13 );
        }

        patch_edid_checksum( &edid[0] );

        // Truncation would collapse both names onto the published path, losing the atomic rename.
        static char szPath[PATH_MAX];
        if ( snprintf( szPath, sizeof( szPath ), "%s.virtual", pszPatchedEdidPath ) >= (int)sizeof( szPath ) )
            return nullptr;

        char szTmpPath[PATH_MAX];
        if ( snprintf( szTmpPath, sizeof( szTmpPath ), "%s.virtual.tmp", pszPatchedEdidPath ) >= (int)sizeof( szTmpPath ) )
            return nullptr;

        pFile = fopen( szTmpPath, "wb" );
        if ( !pFile )
            return nullptr;

        // Fail closed, the returned path gets published.
        bool bWritten = fwrite( edid, 1, ulSize, pFile ) == ulSize;
        bWritten &= fflush( pFile ) == 0;
        bWritten &= fclose( pFile ) == 0;
        if ( !bWritten || rename( szTmpPath, szPath ) != 0 )
            return nullptr;

        return szPath;
    }
}
