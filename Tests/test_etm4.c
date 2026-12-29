/* SPDX-License-Identifier: BSD-3-Clause */

/* Packet-level regression tests for the ETMv4 instruction trace decoder. */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "traceDecoder.h"

struct callbackRecord
{
    uint64_t changeRecord;
    uint64_t addr;
    uint64_t ts;
    uint64_t timestampCount;
    uint64_t cycleCount;
    uint64_t instCount;
    uint64_t qCount;
    uint64_t disposition;
    uint32_t p0Key;
    uint32_t specDepth;
    uint32_t commitCount;
    uint32_t cancelCount;
    uint32_t contextID;
    uint32_t vmid;
    uint32_t eatoms;
    uint32_t natoms;
    uint32_t condCCount;
    uint32_t condRCount;
    uint32_t condResult;
    uint32_t condCKey;
    uint32_t condRKey;
    uint16_t exception;
    enum Mode addrMode;
    bool qUnknown;
    bool condFlush;
    bool timestampCountUnknown;
    bool mispredict;
    bool branchFutureFlush;
};

struct fixture
{
    struct TRACEDecoder decoder;
    unsigned callbacks;
    struct callbackRecord records[32];
};

static int failures;

#define CHECK( condition )                                                     \
    do                                                                         \
    {                                                                          \
        if ( !( condition ) )                                                  \
        {                                                                      \
            fprintf( stderr, "%s:%d: check failed: %s\n",                   \
                     __func__, __LINE__, #condition );                         \
            failures++;                                                        \
        }                                                                      \
    } while ( 0 )

static void _callback( void *data )
{
    struct fixture *f = data;
    if ( f->callbacks >= sizeof( f->records ) / sizeof( f->records[0] ) )
    {
        fprintf( stderr, "test_etm4: callback record overflow\n" );
        failures++;
        return;
    }
    {
        struct callbackRecord *r = &f->records[f->callbacks];
        r->changeRecord = f->decoder.cpu.changeRecord;
        r->addr = f->decoder.cpu.addr;
        r->ts = f->decoder.cpu.ts;
        r->timestampCount = f->decoder.cpu.timestampCount;
        r->timestampCountUnknown = f->decoder.cpu.timestampCountUnknown;
        r->cycleCount = f->decoder.cpu.cycleCount;
        r->instCount = f->decoder.cpu.instCount;
        r->qCount = f->decoder.cpu.qCount;
        r->disposition = f->decoder.cpu.disposition;
        r->p0Key = f->decoder.cpu.p0Key;
        r->specDepth = f->decoder.cpu.specDepth;
        r->commitCount = f->decoder.cpu.commitCount;
        r->cancelCount = f->decoder.cpu.cancelCount;
        r->contextID = f->decoder.cpu.contextID;
        r->vmid = f->decoder.cpu.vmid;
        r->eatoms = f->decoder.cpu.eatoms;
        r->natoms = f->decoder.cpu.natoms;
        r->condCCount = f->decoder.cpu.condCCount;
        r->condRCount = f->decoder.cpu.condRCount;
        r->condResult = f->decoder.cpu.condResult;
        r->condCKey = f->decoder.cpu.condCKey;
        r->condRKey = f->decoder.cpu.condRKey;
        r->exception = f->decoder.cpu.exception;
        r->addrMode = f->decoder.cpu.addrMode;
        r->qUnknown = f->decoder.cpu.qUnknown;
        r->condFlush = f->decoder.cpu.condFlush;
        r->mispredict = f->decoder.cpu.mispredict;
        r->branchFutureFlush = f->decoder.cpu.branchFutureFlush;
    }
    f->callbacks++;
}

static void _initCapabilities( struct fixture *f, uint8_t vmidBytes, uint8_t timestampBits,
                               bool commitOption, uint32_t maxSpecDepth,
                               uint32_t p0KeyMax, uint32_t condKeyMax,
                               uint32_t condSpecialKeys, bool condPassFail )
{
    memset( f, 0, sizeof( *f ) );
    TRACEDecoderInit( &f->decoder, TRACE_PROT_ETM4, false, NULL );
    TRACEDecoderSetETM4Capabilities( &f->decoder, vmidBytes, timestampBits,
                                     commitOption, maxSpecDepth, p0KeyMax,
                                     condKeyMax, condSpecialKeys, condPassFail );
    TRACEDecoderForceSync( &f->decoder, true );
}

static void _init( struct fixture *f, uint8_t vmidBytes, uint8_t timestampBits,
                   bool commitOption )
{
    _initCapabilities( f, vmidBytes, timestampBits, commitOption,
                       32, 32, 32, 0, false );
}

static void _pump( struct fixture *f, const uint8_t *bytes, size_t length )
{
    /* Exercise the byte-at-a-time interface, including payload boundaries. */
    for ( size_t n = 0; n < length; n++ )
    {
        uint8_t byte = bytes[n];
        TRACEDecoderPump( &f->decoder, &byte, 1, _callback, f );
    }
}

static void _resetEvents( struct fixture *f )
{
    f->decoder.cpu.changeRecord = 0;
    f->callbacks = 0;
    memset( f->records, 0, sizeof( f->records ) );
}

static bool _changed( const struct fixture *f, size_t record, enum TRACEchanges event )
{
    return record < f->callbacks &&
           ( f->records[record].changeRecord & ( UINT64_C( 1 ) << event ) ) != 0;
}

static void _destroy( struct fixture *f )
{
    f->decoder.engine->destroy( f->decoder.engine );
}

static size_t _longAddressPacket( uint8_t *packet, uint8_t header, uint64_t address )
{
    bool is1 = ( header == 0x83 || header == 0x86 || header == 0x9b || header == 0x9e );
    bool is64 = ( header == 0x85 || header == 0x86 || header == 0x9d || header == 0x9e );
    unsigned payload = is64 ? 8 : 4;

    packet[0] = header;
    if ( is1 )
    {
        packet[1] = ( address >> 1 ) & 0x7f;
        packet[2] = ( address >> 8 ) & 0xff;
    }
    else
    {
        packet[1] = ( address >> 2 ) & 0x7f;
        packet[2] = ( address >> 9 ) & 0x7f;
    }

    for ( unsigned n = 0; n < payload - 2; n++ )
    {
        packet[3 + n] = ( address >> ( 16 + n * 8 ) ) & 0xff;
    }
    return payload + 1;
}

static void _testLongAddresses( void )
{
    struct fixture f;
    uint8_t packet[9];
    const uint64_t initial = UINT64_C( 0x0123456789abcde0 );

    _init( &f, 4, 64, false );
    _pump( &f, packet, _longAddressPacket( packet, 0x9d, initial ) );
    CHECK( f.decoder.cpu.addr == initial );
    CHECK( f.decoder.cpu.addrMode == TRACE_ADDRMODE_ARM );
    CHECK( f.callbacks == 1 );
    CHECK( TRACEStateChanged( &f.decoder, EV_CH_ADDRESS ) );

    _resetEvents( &f );
    const uint64_t lowWord = UINT64_C( 0x10203040 );
    _pump( &f, packet, _longAddressPacket( packet, 0x9a, lowWord ) );
    CHECK( f.decoder.cpu.addr == ( ( initial & UINT64_C( 0xffffffff00000000 ) ) | lowWord ) );
    _destroy( &f );
}

static void _testShortAddresses( void )
{
    struct fixture f;
    const uint8_t is1[] = { 0x96, 0x80, 0x80 };
    const uint8_t is0[] = { 0x95, 0x49 };

    _init( &f, 4, 64, false );
    _pump( &f, is1, sizeof( is1 ) );
    CHECK( f.decoder.cpu.addr == UINT64_C( 0x8000 ) );
    CHECK( f.decoder.cpu.addrMode == TRACE_ADDRMODE_THUMB );

    _resetEvents( &f );
    _pump( &f, is0, sizeof( is0 ) );
    /* Short addresses preserve bits that are not present in the payload. */
    CHECK( f.decoder.cpu.addr == UINT64_C( 0x8124 ) );
    CHECK( f.decoder.cpu.addrMode == TRACE_ADDRMODE_ARM );
    _destroy( &f );
}

static void _testQImpliedExactAddress( void )
{
    struct fixture f;
    uint8_t packet[9];

    _init( &f, 4, 64, false );
    _pump( &f, packet, _longAddressPacket( packet, 0x9a, UINT64_C( 0x1000 ) ) );
    _pump( &f, packet, _longAddressPacket( packet, 0x9a, UINT64_C( 0x2000 ) ) );
    _resetEvents( &f );

    const uint8_t q[] = { 0xa1, 0x03 };
    _pump( &f, q, sizeof( q ) );
    CHECK( f.decoder.cpu.addr == UINT64_C( 0x1000 ) );
    CHECK( f.decoder.cpu.qCount == 3 );
    CHECK( !f.decoder.cpu.qUnknown );
    CHECK( f.decoder.cpu.eatoms == 0 );
    CHECK( f.decoder.cpu.natoms == 0 );
    CHECK( f.decoder.cpu.instCount == 3 );
    CHECK( f.callbacks == 1 );
    CHECK( _changed( &f, 0, EV_CH_ADDRESS ) );
    CHECK( _changed( &f, 0, EV_CH_Q ) );
    CHECK( !_changed( &f, 0, EV_CH_ENATOMS ) );
    _destroy( &f );
}

static void _testUnnumberedSyncAtoms( void )
{
    struct fixture f;
    const uint8_t address[] = { 0x95, 0x49 };
    const uint8_t threeE[] = { 0x2b };
    const uint8_t fourE[] = { 0x2c };
    /* A=3 and A=4 in 0x28..0x2c encode three and four E Atoms. */

    _init( &f, 4, 64, false );
    _pump( &f, address, sizeof( address ) );
    _resetEvents( &f );
    _pump( &f, threeE, sizeof( threeE ) );
    CHECK( f.decoder.cpu.eatoms == 3 );
    CHECK( f.decoder.cpu.natoms == 0 );
    CHECK( f.decoder.cpu.instCount == 3 );
    CHECK( f.decoder.cpu.disposition == 0x7 );

    _resetEvents( &f );
    _pump( &f, fourE, sizeof( fourE ) );
    CHECK( f.decoder.cpu.eatoms == 4 );
    CHECK( f.decoder.cpu.natoms == 0 );
    CHECK( f.decoder.cpu.instCount == 7 );
    CHECK( f.decoder.cpu.disposition == 0xf );
    _destroy( &f );
}

static void _testTraceInfoContinuation( void )
{
    struct fixture f;
    /* PLCTL selects KEY; KEY is a variable-length, little-endian 7-bit field. */
    const uint8_t continuedKEY[] = { 0x01, 0x02, 0x81, 0x01 };
    /* INFO enables cycle counting and selects CYCT; CYCT is at most 12 bits. */
    const uint8_t continuedCYCT[] = { 0x01, 0x09, 0x01, 0x81, 0x02 };

    _init( &f, 4, 64, false );
    _pump( &f, continuedKEY, sizeof( continuedKEY ) );
    CHECK( TRACEDecoderIsSynced( &f.decoder ) );
    CHECK( f.callbacks == 1 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, continuedCYCT, sizeof( continuedCYCT ) );
    CHECK( TRACEDecoderIsSynced( &f.decoder ) );
    CHECK( f.callbacks == 1 );
    _destroy( &f );
}

static void _testAsyncRecovery( void )
{
    struct fixture f;
    uint8_t stream[11 + 1 + 2 + 2];
    size_t n = 0;

    _init( &f, 4, 64, false );
    TRACEDecoderForceSync( &f.decoder, false );
    memset( stream, 0, 11 );
    n = 11;
    stream[n++] = 0x80;
    stream[n++] = 0x01;
    stream[n++] = 0x00;
    stream[n++] = 0x95;
    stream[n++] = 0x49;
    _pump( &f, stream, n );
    CHECK( TRACEDecoderIsSynced( &f.decoder ) );
    CHECK( f.decoder.cpu.addr == UINT64_C( 0x124 ) );
    _destroy( &f );
}

static void _testExceptionReturnAddress( void )
{
    struct fixture f;
    const uint8_t initial[] = { 0x95, 0x49 };
    /* Exception type 3, E1:E0=01, followed by a short address of 0x100. */
    const uint8_t exception[] = { 0x06, 0x07, 0x95, 0x40 };

    _init( &f, 4, 64, false );
    _pump( &f, initial, sizeof( initial ) );
    _resetEvents( &f );
    _pump( &f, exception, sizeof( exception ) );
    CHECK( f.decoder.cpu.exception == 3 );
    CHECK( f.decoder.cpu.addr == UINT64_C( 0x100 ) );
    CHECK( f.callbacks == 1 );
    CHECK( _changed( &f, 0, EV_CH_EX_ENTRY ) );
    /* EE=01 supplies the exception return address but no Address element. */
    CHECK( !_changed( &f, 0, EV_CH_ADDRESS ) );
    _destroy( &f );
}

static void _testEventAndExtensionPackets( void )
{
    struct fixture f;
    const uint8_t event0[] = { 0x71 };
    const uint8_t ignore[] = { 0x70 };
    const uint8_t events123[] = { 0x7e };
    const uint8_t discard[] = { 0x00, 0x03 };
    const uint8_t overflow[] = { 0x00, 0x05 };

    _init( &f, 4, 64, false );
    _pump( &f, event0, sizeof( event0 ) );
    CHECK( f.callbacks == 1 );
    CHECK( _changed( &f, 0, EV_CH_EVENT0 ) );
    CHECK( !_changed( &f, 0, EV_CH_EVENT1 ) );
    CHECK( f.decoder.cpu.eatoms == 0 );

    _resetEvents( &f );
    _pump( &f, ignore, sizeof( ignore ) );
    CHECK( f.callbacks == 0 );
    CHECK( TRACEDecoderIsSynced( &f.decoder ) );

    _resetEvents( &f );
    _pump( &f, events123, sizeof( events123 ) );
    CHECK( f.callbacks == 1 );
    CHECK( !_changed( &f, 0, EV_CH_EVENT0 ) );
    CHECK( _changed( &f, 0, EV_CH_EVENT1 ) );
    CHECK( _changed( &f, 0, EV_CH_EVENT2 ) );
    CHECK( _changed( &f, 0, EV_CH_EVENT3 ) );

    _resetEvents( &f );
    _pump( &f, discard, sizeof( discard ) );
    CHECK( f.callbacks == 1 );
    CHECK( _changed( &f, 0, EV_CH_DISCARD ) );
    CHECK( _changed( &f, 0, EV_CH_TRACESTOP ) );
    CHECK( _changed( &f, 0, EV_CH_CONDITIONAL ) );
    CHECK( !_changed( &f, 0, EV_CH_CANCELLED ) );
    CHECK( f.decoder.cpu.condFlush );

    _resetEvents( &f );
    _pump( &f, overflow, sizeof( overflow ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.decoder.cpu.overflows == 1 );
    CHECK( _changed( &f, 0, EV_CH_OVERFLOW ) );
    CHECK( _changed( &f, 0, EV_CH_DISCARD ) );
    CHECK( _changed( &f, 0, EV_CH_CONDITIONAL ) );
    CHECK( f.decoder.cpu.condFlush );
    _destroy( &f );
}

static void _testConditionalPayloadBoundaries( void )
{
    struct fixture f;
    const uint8_t address[] = { 0x95, 0x49 };
    const uint8_t stream[] = { 0x6d, 0x01, 0x50, 0x00, 0xf7 };

    _init( &f, 4, 64, false );
    _pump( &f, address, sizeof( address ) );
    _resetEvents( &f );
    _pump( &f, stream, sizeof( stream ) );
    /* The final 0xf7 is an E Atom; the conditional packets add no Atoms. */
    CHECK( f.decoder.cpu.eatoms == 1 );
    CHECK( f.decoder.cpu.natoms == 0 );
    CHECK( f.decoder.cpu.instCount == 1 );
    /* Three reportable packets: conditional instruction, conditional result, E Atom. */
    CHECK( f.callbacks == 3 );
    CHECK( TRACEDecoderIsSynced( &f.decoder ) );
    _destroy( &f );
}

static void _testTimestampAndCycleUnknown( void )
{
    struct fixture f;
    const uint8_t setup[] = { 0x01, 0x09, 0x01, 0x28 };
    const uint8_t firstCount[] = { 0x0e, 0x00, 0x00 };
    const uint8_t unknownTS[] = { 0x02, 0x01 };
    const uint8_t knownTS[] = { 0x03, 0x01, 0x05 };

    _init( &f, 4, 64, false );
    _pump( &f, setup, sizeof( setup ) );
    _pump( &f, firstCount, sizeof( firstCount ) );
    CHECK( f.decoder.cpu.cycleCount == 40 );

    _resetEvents( &f );
    _pump( &f, unknownTS, sizeof( unknownTS ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].ts == 1 );
    CHECK( f.records[0].timestampCountUnknown );
    CHECK( f.records[0].cycleCount == 40 );
    CHECK( _changed( &f, 0, EV_CH_TSTAMP ) );
    CHECK( !_changed( &f, 0, EV_CH_CYCLECOUNT ) );

    _resetEvents( &f );
    _pump( &f, knownTS, sizeof( knownTS ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].ts == 1 );
    CHECK( f.records[0].timestampCount == 5 );
    CHECK( !f.records[0].timestampCountUnknown );
    CHECK( f.records[0].cycleCount == 40 );
    CHECK( !_changed( &f, 0, EV_CH_CYCLECOUNT ) );
    _destroy( &f );

    const uint8_t stickySetup[] = { 0x01, 0x0d, 0x01, 0x01, 0x0a };
    const uint8_t knownCount[] = { 0x0e, 0x00, 0x00 };
    const uint8_t unknownCount[] = { 0x0f, 0x00 };
    const uint8_t laterCount[] = { 0x10 };
    _init( &f, 4, 64, false );
    _pump( &f, stickySetup, sizeof( stickySetup ) );
    _pump( &f, knownCount, sizeof( knownCount ) );
    CHECK( f.decoder.cpu.cycleCount == 10 );
    _pump( &f, unknownCount, sizeof( unknownCount ) );
    CHECK( f.decoder.cpu.cycleCount == COUNT_UNKNOWN );
    _pump( &f, laterCount, sizeof( laterCount ) );
    CHECK( f.decoder.cpu.cycleCount == COUNT_UNKNOWN );
    _destroy( &f );
}

static void _testP0CommitAndFunctionReturn( void )
{
    struct fixture f;
    const uint8_t atomSetup[] = { 0x01, 0x06, 0x03, 0x00 };
    const uint8_t atom[] = { 0xf7 };
    const uint8_t functionReturn[] = { 0x05 };
    const uint8_t q[] = { 0xac, 0x01 };

    _initCapabilities( &f, 4, 64, false, 4, 4, 32, 0, false );
    _pump( &f, atomSetup, sizeof( atomSetup ) );
    _resetEvents( &f );
    _pump( &f, atom, sizeof( atom ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].p0Key == 0 );
    CHECK( f.records[0].specDepth == 1 );
    CHECK( _changed( &f, 0, EV_CH_ENATOMS ) );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 4, 4, 32, 0, false );
    _pump( &f, atomSetup, sizeof( atomSetup ) );
    _resetEvents( &f );
    _pump( &f, functionReturn, sizeof( functionReturn ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].p0Key == 0 );
    CHECK( f.records[0].specDepth == 1 );
    CHECK( f.records[0].branchFutureFlush );
    CHECK( _changed( &f, 0, EV_CH_BRANCH_FUTURE_FLUSH ) );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 4, 4, 32, 0, false );
    _pump( &f, atomSetup, sizeof( atomSetup ) );
    _resetEvents( &f );
    _pump( &f, q, sizeof( q ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].p0Key == 0 );
    CHECK( f.records[0].specDepth == 1 );
    CHECK( f.records[0].qCount == 1 );
    _destroy( &f );

    const uint8_t fullSetup[] = { 0x01, 0x06, 0x03, 0x04 };
    _initCapabilities( &f, 4, 64, false, 4, 4, 32, 0, false );
    _pump( &f, fullSetup, sizeof( fullSetup ) );
    _resetEvents( &f );
    _pump( &f, q, sizeof( q ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].p0Key == 0 );
    CHECK( f.records[0].specDepth == 4 );
    CHECK( f.records[0].commitCount == 1 );
    CHECK( _changed( &f, 0, EV_CH_COMMIT ) );
    _destroy( &f );

    const uint8_t commitSetup[] = { 0x01, 0x06, 0x05, 0x05 };
    const uint8_t commit[] = { 0x2d, 0x01 };
    const uint8_t badCommit[] = { 0x2d, 0x00 };
    _init( &f, 4, 64, false );
    _pump( &f, commitSetup, sizeof( commitSetup ) );
    _resetEvents( &f );
    _pump( &f, commit, sizeof( commit ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].commitCount == 1 );
    CHECK( f.records[0].specDepth == 4 );
    CHECK( _changed( &f, 0, EV_CH_COMMIT ) );
    _resetEvents( &f );
    _pump( &f, badCommit, sizeof( badCommit ) );
    CHECK( f.callbacks == 0 );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );
    _destroy( &f );
}

static void _testCancelAndMispredict( void )
{
    struct fixture f;
    const uint8_t setup[] = { 0x01, 0x06, 0x03, 0x02 };
    const uint8_t packets[4][2] = {
        { 0x2e, 0x01 }, { 0x2f, 0x01 }, { 0x34, 0x00 }, { 0x38, 0x00 }
    };
    const uint32_t keys[] = { 2, 2, 2, 1 };
    const uint32_t depths[] = { 1, 1, 1, 0 };
    const uint32_t cancels[] = { 1, 1, 1, 2 };

    for ( unsigned n = 0; n < 4; n++ )
    {
        size_t length = n < 2 ? 2 : 1;
        _initCapabilities( &f, 4, 64, false, 4, 4, 32, 0, false );
        _pump( &f, setup, sizeof( setup ) );
        _resetEvents( &f );
        _pump( &f, packets[n], length );
        CHECK( f.callbacks == 1 );
        CHECK( f.records[0].p0Key == keys[n] );
        CHECK( f.records[0].specDepth == depths[n] );
        CHECK( f.records[0].cancelCount == cancels[n] );
        CHECK( _changed( &f, 0, EV_CH_CANCELLED ) == ( n < 4 ) );
        CHECK( f.records[0].mispredict == ( n > 0 ) );
        CHECK( f.records[0].condFlush == ( n > 0 ) );
        _destroy( &f );
    }

    _initCapabilities( &f, 4, 64, false, 4, 4, 32, 0, false );
    _pump( &f, setup, sizeof( setup ) );
    _resetEvents( &f );
    const uint8_t mispredict[] = { 0x30 };
    _pump( &f, mispredict, sizeof( mispredict ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].mispredict );
    CHECK( f.records[0].condFlush );
    CHECK( f.records[0].cancelCount == 0 );
    CHECK( _changed( &f, 0, EV_CH_MISPREDICT ) );
    CHECK( _changed( &f, 0, EV_CH_CONDITIONAL ) );
    CHECK( !_changed( &f, 0, EV_CH_CANCELLED ) );
    _destroy( &f );
}

static void _testConditionalTokens( void )
{
    struct fixture f;
    const uint8_t format2[] = { 0x48 };
    const uint8_t format4[] = { 0x44 };
    const uint8_t apsr3[] = { 0x5f, 0xf3 };
    const uint8_t passFail3[] = { 0x5f, 0xf7 };

    _init( &f, 4, 64, false );
    _pump( &f, format2, sizeof( format2 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0x2 );
    CHECK( f.records[0].condCCount == 1 );
    CHECK( f.records[0].condRCount == 1 );
    CHECK( f.records[0].condRKey == 1 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, format4, sizeof( format4 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0x2 );
    CHECK( f.records[0].condCCount == 0 );
    CHECK( f.records[0].condRKey == 31 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, apsr3, sizeof( apsr3 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0xa );
    CHECK( f.records[0].condCCount == 1 );
    CHECK( f.records[0].condRCount == 1 );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 32, 32, 32, 0, true );
    _pump( &f, passFail3, sizeof( passFail3 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 1 );
    CHECK( f.records[0].condCCount == 1 );
    CHECK( f.records[0].condRCount == 1 );
    _destroy( &f );
}

static void _testConditionalTokenEncodings( void )
{
    struct fixture f;
    const uint8_t noFlags[] = { 0x5f, 0xf7 }; /* Four-bit token 0b0111. */
    const uint8_t zSet[] = { 0x5f, 0xfb };    /* Four-bit token 0b1011. */
    const uint8_t multiple[] = { 0x5f, 0xf4 }; /* C-set, then N-set tokens. */
    const uint8_t nAndCSet[] = { 0x5f, 0xf3 }; /* Four-bit token 0b0011. */
    const uint8_t apsrFormat1[] = { 0x6e, 0x02 };
    const uint8_t passFormat1[] = { 0x6e, 0x01 };
    const uint8_t passFormat1CI[] = { 0x6f, 0x11 };
    const uint8_t passBadSBZ[] = { 0x6e, 0x02 };
    const uint8_t passBadToken[] = { 0x50, 0x02 };

    _init( &f, 4, 64, false );
    _pump( &f, noFlags, sizeof( noFlags ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0 );
    CHECK( f.records[0].condCCount == 1 );
    CHECK( f.records[0].condRCount == 1 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, zSet, sizeof( zSet ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0x4 );
    CHECK( f.records[0].condCCount == 1 );
    CHECK( f.records[0].condRCount == 1 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, multiple, sizeof( multiple ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0x8 );
    CHECK( f.records[0].condCCount == 2 );
    CHECK( f.records[0].condRCount == 2 );
    CHECK( f.records[0].condCKey == 2 );
    CHECK( f.records[0].condRKey == 2 );
    _destroy( &f );

    /* The APSR tokens are a prefix code (00, 01, 10, 0011, 0111, 1011, and 1111 for null), so
     * every bit pattern is a run of defined tokens and there is no invalid one to reject. */
    _init( &f, 4, 64, false );
    _pump( &f, nAndCSet, sizeof( nAndCSet ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0xa );
    CHECK( f.records[0].condCCount == 1 );
    CHECK( f.records[0].condRCount == 1 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, apsrFormat1, sizeof( apsrFormat1 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 0x2 );
    CHECK( f.records[0].condRCount == 1 );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 32, 32, 32, 0, true );
    _pump( &f, passFormat1, sizeof( passFormat1 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 1 );
    CHECK( f.records[0].condRCount == 1 );
    CHECK( f.records[0].condCCount == 0 );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 32, 32, 32, 0, true );
    _pump( &f, passFormat1CI, sizeof( passFormat1CI ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condResult == 1 );
    CHECK( f.records[0].condRCount == 1 );
    CHECK( f.records[0].condCCount == 1 );
    CHECK( f.records[0].condCKey == 1 );
    CHECK( f.records[0].condRKey == 1 );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 32, 32, 32, 0, true );
    _pump( &f, passBadSBZ, sizeof( passBadSBZ ) );
    CHECK( f.callbacks == 0 );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 32, 32, 32, 0, true );
    _pump( &f, passBadToken, sizeof( passBadToken ) );
    CHECK( f.callbacks == 0 );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );
    _destroy( &f );
}

static void _testConditionalExplicitKeys( void )
{
    struct fixture f;
    const uint8_t specialC[] = { 0x6c, 0x10 };
    const uint8_t nextC[] = { 0x40 };
    const uint8_t specialR[] = { 0x6e, 0x80, 0x04 };
    const uint8_t nextR[] = { 0x48 };
    const uint8_t forbiddenCI[] = { 0x6f, 0x80, 0x04 };
    const uint8_t reserved[] = { 0x60 };

    _initCapabilities( &f, 4, 64, false, 32, 32, 16, 1, false );
    _pump( &f, specialC, sizeof( specialC ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condCKey == 16 );
    CHECK( f.records[0].condCCount == 1 );
    _resetEvents( &f );
    _pump( &f, nextC, sizeof( nextC ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condCKey == 2 );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 32, 32, 32, 1, false );
    _pump( &f, specialR, sizeof( specialR ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condRKey == 32 );
    CHECK( f.records[0].condRCount == 1 );
    _resetEvents( &f );
    _pump( &f, nextR, sizeof( nextR ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].condRKey == 2 );
    CHECK( f.records[0].condCCount == 2 );
    _destroy( &f );

    _initCapabilities( &f, 4, 64, false, 32, 32, 32, 1, false );
    _pump( &f, forbiddenCI, sizeof( forbiddenCI ) );
    CHECK( f.callbacks == 0 );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, reserved, sizeof( reserved ) );
    CHECK( f.callbacks == 0 );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );
    _destroy( &f );
}

static void _testQMaximumAndUnknownCounts( void )
{
    struct fixture f;
    const uint8_t maximum[] = {
        0xac, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0x01
    };
    const uint8_t unknown[] = { 0xaf };
    const uint8_t zero[] = { 0xac, 0x00 };

    _init( &f, 4, 64, false );
    _pump( &f, maximum, sizeof( maximum ) );
    CHECK( f.callbacks == 1 );
    CHECK( !f.records[0].qUnknown );
    CHECK( f.records[0].qCount == UINT64_MAX );
    CHECK( f.records[0].instCount == UINT64_MAX );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, unknown, sizeof( unknown ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].qUnknown );
    CHECK( f.records[0].qCount == 0 );
    CHECK( f.records[0].instCount == 0 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, zero, sizeof( zero ) );
    CHECK( f.callbacks == 0 );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );
    _destroy( &f );
}

static void _testCycleCountFormats( void )
{
    struct fixture f;
    const uint8_t setup[] = { 0x01, 0x0d, 0x01, 0x05, 0x0a };
    const uint8_t format1[] = { 0x0e, 0x02, 0x00 };
    const uint8_t format2[] = { 0x0c, 0x10 };
    const uint8_t format3[] = { 0x1c };

    _init( &f, 4, 64, false );
    _pump( &f, setup, sizeof( setup ) );
    _resetEvents( &f );
    _pump( &f, format1, sizeof( format1 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].commitCount == 2 );
    CHECK( f.records[0].specDepth == 3 );
    CHECK( f.records[0].cycleCount == 10 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, setup, sizeof( setup ) );
    _resetEvents( &f );
    _pump( &f, format2, sizeof( format2 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].commitCount == 2 );
    CHECK( f.records[0].specDepth == 3 );
    CHECK( f.records[0].cycleCount == 10 );
    _destroy( &f );

    const uint8_t format2F[] = { 0x0d, 0xf0 };
    _initCapabilities( &f, 4, 64, false, 4, 4, 32, 0, false );
    const uint8_t fullSetup[] = { 0x01, 0x0d, 0x01, 0x04, 0x0a };
    _pump( &f, fullSetup, sizeof( fullSetup ) );
    _resetEvents( &f );
    _pump( &f, format2F, sizeof( format2F ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].commitCount == 4 );
    CHECK( f.records[0].specDepth == 0 );
    CHECK( f.records[0].cycleCount == 10 );
    _destroy( &f );

    _init( &f, 4, 64, false );
    _pump( &f, setup, sizeof( setup ) );
    _resetEvents( &f );
    _pump( &f, format3, sizeof( format3 ) );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].commitCount == 4 );
    CHECK( f.records[0].specDepth == 1 );
    CHECK( f.records[0].cycleCount == 10 );
    _destroy( &f );
}

int main( void )
{
    _testLongAddresses();
    _testShortAddresses();
    _testQImpliedExactAddress();
    _testUnnumberedSyncAtoms();
    _testTraceInfoContinuation();
    _testAsyncRecovery();
    _testExceptionReturnAddress();
    _testEventAndExtensionPackets();
    _testConditionalPayloadBoundaries();
    _testTimestampAndCycleUnknown();
    _testP0CommitAndFunctionReturn();
    _testCancelAndMispredict();
    _testConditionalTokens();
    _testConditionalTokenEncodings();
    _testConditionalExplicitKeys();
    _testQMaximumAndUnknownCounts();
    _testCycleCountFormats();

    if ( failures )
    {
        fprintf( stderr, "test_etm4: %d check(s) failed\n", failures );
        return 1;
    }
    puts( "test_etm4: all packet regression checks passed" );
    return 0;
}
