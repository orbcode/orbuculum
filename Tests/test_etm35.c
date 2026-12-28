/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Packet-level tests for the ETMv3 instruction trace decoder.
 *
 * Every case here is taken from the Embedded Trace Macrocell Architecture Specification, ARM IHI0014Q,
 * Chapter 7; the figure, table or example that it comes from is given with it. The packets are made up
 * by hand or by the small encoder below, which is written from the figures and shares nothing with the
 * decoder.
 */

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
    uint64_t cycleCount;
    uint64_t disposition;
    uint32_t contextID;
    uint32_t vmid;
    uint32_t eatoms;
    uint32_t natoms;
    uint32_t watoms;
    uint16_t exception;
    uint16_t resume;
    enum Mode addrMode;
    enum Reason reason;
    bool nonSecure;
    bool altISA;
    bool hyp;
};

struct fixture
{
    struct TRACEDecoder decoder;
    unsigned callbacks;
    struct callbackRecord records[64];
};

static int failures;
static int checks;

#define CHECK( condition )                                                     \
    do                                                                         \
    {                                                                          \
        checks++;                                                              \
        if ( !( condition ) )                                                  \
        {                                                                      \
            fprintf( stderr, "%s:%d: check failed: %s\n",                      \
                     __func__, __LINE__, #condition );                         \
            failures++;                                                        \
        }                                                                      \
    } while ( 0 )

static void _callback( void *data )
{
    struct fixture *f = data;

    if ( f->callbacks >= sizeof( f->records ) / sizeof( f->records[0] ) )
    {
        fprintf( stderr, "test_etm35: callback record overflow\n" );
        failures++;
        return;
    }

    struct callbackRecord *r = &f->records[f->callbacks++];
    struct TRACECPUState *cpu = &f->decoder.cpu;
    r->changeRecord = cpu->changeRecord;
    r->addr = cpu->addr;
    r->ts = cpu->ts;
    r->cycleCount = cpu->cycleCount;
    r->disposition = cpu->disposition;
    r->contextID = cpu->contextID;
    r->vmid = cpu->vmid;
    r->eatoms = cpu->eatoms;
    r->natoms = cpu->natoms;
    r->watoms = cpu->watoms;
    r->exception = cpu->exception;
    r->resume = cpu->resume;
    r->addrMode = cpu->addrMode;
    r->reason = cpu->reason;
    r->nonSecure = cpu->nonSecure;
    r->altISA = cpu->altISA;
    r->hyp = cpu->hyp;

    /* Each report stands alone, as it does for a user that takes the changes as it is told of them */
    cpu->changeRecord = 0;
}

static void _pump( struct fixture *f, const uint8_t *bytes, size_t length )
{
    /* A byte at a time, so that nothing can depend on where a buffer happens to end */
    for ( size_t n = 0; n < length; n++ )
    {
        uint8_t byte = bytes[n];
        TRACEDecoderPump( &f->decoder, &byte, 1, _callback, f );
    }
}

#define PUMP( f, ... ) do { const uint8_t _b[] = { __VA_ARGS__ }; _pump( f, _b, sizeof( _b ) ); } while ( 0 )

static void _reset( struct fixture *f )
{
    f->decoder.cpu.changeRecord = 0;
    f->callbacks = 0;
    memset( f->records, 0, sizeof( f->records ) );
}

static bool _changed( const struct fixture *f, size_t record, enum TRACEchanges event )
{
    return record < f->callbacks && ( f->records[record].changeRecord & ( UINT64_C( 1 ) << event ) ) != 0;
}

static void _destroy( struct fixture *f )
{
    f->decoder.engine->destroy( f->decoder.engine );
}

static void _raw( struct fixture *f, bool alt )
{
    memset( f, 0, sizeof( *f ) );
    TRACEDecoderInit( &f->decoder, TRACE_PROT_ETM35, alt, NULL );
}

/* 7.10.4; five or more zeros and then 0x80 */
static void _async( struct fixture *f )
{
    PUMP( f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80 );
}

/* Figure 7-42, Normal I-sync packet with no context ID. state is 'T', 'A' or 'J'. */
static void _isync( struct fixture *f, uint8_t reason, char state, uint32_t address )
{
    uint8_t info = 0x01 | ( reason << 5 ) | ( ( state == 'J' ) ? 0x10 : 0 );
    uint32_t a = ( state == 'T' ) ? ( address | 1 ) : address;
    PUMP( f, 0x08, info, a & 0xff, ( a >> 8 ) & 0xff, ( a >> 16 ) & 0xff, ( a >> 24 ) & 0xff );
}

/* A decoder that has synchronised, at the address and in the state given, with nothing yet reported */
static void _start( struct fixture *f, bool alt, char state, uint32_t address )
{
    _raw( f, alt );
    _async( f );
    _isync( f, 1, state, address );
    _reset( f );
}

/* ---- Branch packet encoder, from Figures 7-3 to 7-5 (address bytes) and 7-12 to 7-24 (alternative encoding) ---- */

struct branch
{
    char state;                /* 'T', 'A' or 'J', which sets the alignment (and is given by a fifth byte) */
    uint32_t address;
    unsigned addressBytes;     /* 1 to 5 */
    bool alt;                  /* Alternative encoding */
    int infoBytes;             /* Exception information bytes; 0, or 1 to 3 as below */
    uint8_t info[3];
};

static size_t _branch( const struct branch *b, uint8_t *out )
{
    unsigned shift = ( b->state == 'A' ) ? 2 : ( b->state == 'T' ) ? 1 : 0;
    uint32_t v = b->address >> shift;
    size_t n = 0;

    for ( unsigned k = 0; k < b->addressBytes; k++ )
    {
        bool last = ( k == b->addressBytes - 1 );

        if ( k == 0 )
        {
            out[n++] = ( last ? 0 : 0x80 ) | ( ( v & 0x3f ) << 1 ) | 1;
            v >>= 6;
        }
        else if ( k == 4 )
        {
            /* Table 7-6; bit 6 says that exception information follows, and the bits below say what state */
            uint8_t c = b->infoBytes ? 0x40 : 0;

            if ( b->state == 'A' )
            {
                c |= 0x08 | ( v & 0x07 );
            }
            else if ( b->state == 'T' )
            {
                c |= 0x10 | ( v & 0x0f );
            }
            else
            {
                c |= 0x20 | ( v & 0x1f );
            }

            out[n++] = c;
        }
        else if ( !last )
        {
            out[n++] = 0x80 | ( v & 0x7f );
            v >>= 7;
        }
        else if ( b->alt )
        {
            /* Table 7-8; bit 7 clear, bit 6 for exception information to follow, six bits of address */
            out[n++] = ( b->infoBytes ? 0x40 : 0 ) | ( v & 0x3f );
        }
        else
        {
            /* Original encoding; seven bits of address, and there can be nothing after it */
            out[n++] = v & 0x7f;
        }
    }

    for ( int k = 0; k < b->infoBytes; k++ )
    {
        out[n++] = b->info[k];
    }

    return n;
}

/* How many address bits a packet of this many bytes carries, counted from the least significant that is traced */
static unsigned _bitsCarried( char state, unsigned bytes, bool alt )
{
    if ( bytes == 5 )
    {
        return 32;
    }

    unsigned bits = 6 + 7 * ( bytes - 1 ) - ( ( alt && bytes > 1 ) ? 1 : 0 );
    return bits + ( ( state == 'A' ) ? 2 : ( state == 'T' ) ? 1 : 0 );
}

/* ================================================================================================ */

/* 7.10.4, A-sync, and that nothing is reported until there has been an I-sync */
static void _testSynchronisation( void )
{
    struct fixture f;

    _raw( &f, true );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );

    /* Four zeros is not enough */
    PUMP( &f, 0x00, 0x00, 0x00, 0x00, 0x80 );
    CHECK( !TRACEDecoderIsSynced( &f.decoder ) );

    /* Five is, and so are more */
    PUMP( &f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80 );
    CHECK( TRACEDecoderIsSynced( &f.decoder ) );

    /* Atoms and a branch before there has been an I-sync; there is nothing to apply them to */
    PUMP( &f, 0x84, 0x21 );
    CHECK( f.callbacks == 0 );

    _isync( &f, 1, 'T', 0x20000104 );
    CHECK( f.callbacks == 1 );
    CHECK( _changed( &f, 0, EV_CH_ADDRESS ) );
    CHECK( _changed( &f, 0, EV_CH_TRACESTART ) );
    CHECK( !_changed( &f, 0, EV_CH_ENATOMS ) );
    CHECK( f.records[0].addr == 0x20000104 );

    /* The example in 7.10.4; A-sync followed by a single E */
    _reset( &f );
    PUMP( &f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x84 );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].eatoms == 1 && f.records[0].natoms == 0 );
    _destroy( &f );
}

/* Figure 7-42 and Tables 7-20, 7-21 */
static void _testISync( void )
{
    struct fixture f;

    /* Thumb, and the reason codes. The capture this is from is an STM32F427; 08 61 05 01 00 20. */
    _raw( &f, true );
    _async( &f );
    PUMP( &f, 0x08, 0x61, 0x05, 0x01, 0x00, 0x20 );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].addr == 0x20000104 );
    CHECK( f.records[0].addrMode == TRACE_ADDRMODE_THUMB );
    CHECK( f.records[0].reason == TRACE_REASON_EXITDBG );
    CHECK( _changed( &f, 0, EV_CH_TRACESTART ) );
    CHECK( !_changed( &f, 0, EV_CH_OVERFLOW ) );
    CHECK( f.decoder.cpu.thumb );

    /* Periodic, with trace running; there is no gap, and it is neither a start nor an overflow */
    _reset( &f );
    _isync( &f, 0, 'T', 0x20000200 );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].addr == 0x20000200 );
    CHECK( f.records[0].reason == TRACE_REASON_PERIODIC );
    CHECK( !_changed( &f, 0, EV_CH_TRACESTART ) );
    CHECK( !_changed( &f, 0, EV_CH_OVERFLOW ) );

    /* Tracing enabled */
    _reset( &f );
    _isync( &f, 1, 'T', 0x20000300 );
    CHECK( _changed( &f, 0, EV_CH_TRACESTART ) );
    CHECK( f.records[0].reason == TRACE_REASON_TRACEON );

    /* Restarted after overflow, twice running. Each one is trace having been lost. */
    _reset( &f );
    _isync( &f, 2, 'T', 0x20000400 );
    _isync( &f, 2, 'T', 0x20000500 );
    CHECK( f.callbacks == 2 );
    CHECK( _changed( &f, 0, EV_CH_OVERFLOW ) && !_changed( &f, 0, EV_CH_TRACESTART ) );
    CHECK( _changed( &f, 1, EV_CH_OVERFLOW ) );
    CHECK( f.records[1].addr == 0x20000500 );
    CHECK( f.decoder.cpu.overflows == 2 );

    /* ARM state; bit 0 of the address clear, and the address is word aligned */
    _reset( &f );
    _isync( &f, 0, 'A', 0x00008000 );
    CHECK( f.records[0].addr == 0x00008000 );
    CHECK( f.records[0].addrMode == TRACE_ADDRMODE_ARM );
    CHECK( _changed( &f, 0, EV_CH_THUMB ) );
    CHECK( !f.decoder.cpu.thumb );

    /* Jazelle; the J bit, and bit 0 of the address is part of the address */
    _reset( &f );
    _isync( &f, 0, 'J', 0x00009003 );
    CHECK( f.records[0].addr == 0x00009003 );
    CHECK( f.records[0].addrMode == TRACE_ADDRMODE_JAZELLE );
    CHECK( _changed( &f, 0, EV_CH_JAZELLE ) );

    /* The rest of the information byte; NS (bit 3), AltISA (bit 2), Hyp (bit 1) */
    _reset( &f );
    PUMP( &f, 0x08, 0x01 | 0x08 | 0x04 | 0x02, 0x01, 0x00, 0x00, 0x10 );
    CHECK( f.records[0].nonSecure && f.records[0].altISA && f.records[0].hyp );
    CHECK( _changed( &f, 0, EV_CH_SECURE ) && _changed( &f, 0, EV_CH_ALTISA ) && _changed( &f, 0, EV_CH_HYP ) );
    CHECK( f.records[0].addr == 0x10000000 && f.records[0].addrMode == TRACE_ADDRMODE_THUMB );
    _destroy( &f );

    /* With context ID bytes, as set by ETMCR bits 15:14 */
    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, false, false, 2, false, false, false, false );
    _async( &f );
    PUMP( &f, 0x08, 0x34, 0x12, 0x21, 0x01, 0x00, 0x00, 0x20 );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].contextID == 0x1234 );
    CHECK( _changed( &f, 0, EV_CH_CONTEXTID ) );
    CHECK( f.records[0].addr == 0x20000000 );

    /* ...and a Context ID packet of the same size (Figure 7-30) */
    _reset( &f );
    PUMP( &f, 0x6e, 0x78, 0x56, 0x84 );
    CHECK( f.callbacks == 2 );
    CHECK( f.records[0].contextID == 0x5678 && _changed( &f, 0, EV_CH_CONTEXTID ) );
    CHECK( f.records[1].eatoms == 1 );
    _destroy( &f );

    /* Figure 7-46, data-only; there is no address */
    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, false, false, 0, false, false, true, false );
    _async( &f );
    PUMP( &f, 0x08, 0x29, 0x0c );
    CHECK( f.callbacks == 2 );
    CHECK( _changed( &f, 0, EV_CH_TRACESTART ) && f.records[0].nonSecure );
    CHECK( _changed( &f, 1, EV_CH_TRIGGER ) );
    _destroy( &f );
}

/* Figure 7-43, and 7.3.4 for what the count means */
static void _testISyncCycleCount( void )
{
    struct fixture f;

    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, true, true, 0, false, false, false, false );
    _async( &f );
    PUMP( &f, 0x70, 0x85, 0x01, 0x21, 0x05, 0x01, 0x00, 0x20 );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].cycleCount == 133 );
    CHECK( _changed( &f, 0, EV_CH_CYCLECOUNT ) && _changed( &f, 0, EV_CH_TRACESTART ) );
    CHECK( f.records[0].addr == 0x20000104 );

    /* A count of zero is the counter having overflowed */
    _reset( &f );
    PUMP( &f, 0x70, 0x00, 0x21, 0x09, 0x01, 0x00, 0x20 );
    CHECK( f.records[0].cycleCount == COUNT_UNKNOWN );
    CHECK( f.records[0].addr == 0x20000108 );

    /* In ETMv3.5 the count with an overflow cannot be relied on */
    _reset( &f );
    PUMP( &f, 0x70, 0x07, 0x41, 0x0d, 0x01, 0x00, 0x20 );
    CHECK( f.records[0].cycleCount == COUNT_UNKNOWN );
    CHECK( _changed( &f, 0, EV_CH_OVERFLOW ) );

    /* The longest; five bytes, of which the last has four bits */
    _reset( &f );
    PUMP( &f, 0x70, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x21, 0x01, 0x00, 0x00, 0x20 );
    CHECK( f.records[0].cycleCount == 0xffffffff );
    CHECK( f.records[0].addr == 0x20000000 );
    _destroy( &f );
}

/* Figure 7-44, Load/Store in Progress */
static void _testISyncLSiP( void )
{
    struct fixture f;

    _raw( &f, true );
    _async( &f );

    /* Data instruction at 0x00008010 (ARM), with the instruction now executing at 0x00008024; one byte of that */
    PUMP( &f, 0x08, 0xa1, 0x10, 0x80, 0x00, 0x00, 0x13 );
    CHECK( f.callbacks == 2 );

    /* The data instruction is implied to have executed, as if there were an E atom for it */
    CHECK( f.records[0].addr == 0x00008010 );
    CHECK( _changed( &f, 0, EV_CH_ADDRESS ) && _changed( &f, 0, EV_CH_ENATOMS ) );
    CHECK( f.records[0].eatoms == 1 && f.records[0].natoms == 0 && f.records[0].disposition == 1 );
    CHECK( _changed( &f, 0, EV_CH_ISLSIP ) );

    /* ...and then the address that trace carries on from, compressed relative to it. 0x13 is Address[7:2] = 9. */
    CHECK( f.records[1].addr == 0x00008024 );
    CHECK( _changed( &f, 1, EV_CH_ADDRESS ) && !_changed( &f, 1, EV_CH_ENATOMS ) );

    /* A longer one; two bytes, alternative encoding. Then an atom, to see that it has gone back to headers. */
    _reset( &f );
    PUMP( &f, 0x08, 0xa1, 0x10, 0x80, 0x00, 0x00, 0x81, 0x01, 0x84 );
    CHECK( f.callbacks == 3 );
    CHECK( f.records[1].addr == 0x00008100 );
    CHECK( f.records[2].eatoms == 1 );
    _destroy( &f );
}

/* Table 7-2 and Example 7-1 */
static void _testPHeaders( void )
{
    struct fixture f;

    _start( &f, true, 'T', 0x20000000 );

    /* "A header of value b11001000 ... is a format 1 P-header representing the atoms EEN" */
    PUMP( &f, 0xc8 );
    CHECK( f.callbacks == 1 && _changed( &f, 0, EV_CH_ENATOMS ) );
    CHECK( f.records[0].eatoms == 2 && f.records[0].natoms == 1 );
    CHECK( f.records[0].disposition == 0x3 );

    /* "A header of value b10001010 ... is a format 2 P-header representing the atoms NE" */
    _reset( &f );
    PUMP( &f, 0x8a );
    CHECK( f.records[0].eatoms == 1 && f.records[0].natoms == 1 );
    CHECK( f.records[0].disposition == 0x2 );

    /* The other three of format 2; EE, EN, NN */
    _reset( &f );
    PUMP( &f, 0x82, 0x86, 0x8e );
    CHECK( f.callbacks == 3 );
    CHECK( f.records[0].eatoms == 2 && f.records[0].disposition == 0x3 );
    CHECK( f.records[1].eatoms == 1 && f.records[1].natoms == 1 && f.records[1].disposition == 0x1 );
    CHECK( f.records[2].eatoms == 0 && f.records[2].natoms == 2 && f.records[2].disposition == 0x0 );

    /* Format 1 at its limits; fifteen E, fifteen E and an N, a lone N */
    _reset( &f );
    PUMP( &f, 0xbc, 0xfc, 0xc0 );
    CHECK( f.records[0].eatoms == 15 && f.records[0].natoms == 0 && f.records[0].disposition == 0x7fff );
    CHECK( f.records[1].eatoms == 15 && f.records[1].natoms == 1 && f.records[1].disposition == 0x7fff );
    CHECK( f.records[2].eatoms == 0 && f.records[2].natoms == 1 && f.records[2].disposition == 0 );

    /* Reserved encodings (b1001xx10, b101xxx10, b11xxxx10) say nothing, and what follows them still decodes */
    _reset( &f );
    PUMP( &f, 0x92, 0xa2, 0xc2, 0x84 );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].eatoms == 1 );
    _destroy( &f );
}

/* Table 7-3 and Example 7-2 */
static void _testPHeadersCycleAccurate( void )
{
    struct fixture f;

    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, true, true, 0, false, false, false, false );
    _async( &f );
    _isync( &f, 1, 'T', 0x20000000 );
    _reset( &f );

    /* "b1100 1000 ... is a format 1 P-header representing the atoms WEWEWN" */
    PUMP( &f, 0xc8 );
    CHECK( f.records[0].eatoms == 2 && f.records[0].natoms == 1 && f.records[0].watoms == 3 );
    CHECK( f.records[0].disposition == 0x3 );
    CHECK( _changed( &f, 0, EV_CH_ENATOMS ) && _changed( &f, 0, EV_CH_WATOMS ) );

    /* "b1000 1010 ... is a format 2 P-header representing the atoms WNE" */
    _reset( &f );
    PUMP( &f, 0x8a );
    CHECK( f.records[0].eatoms == 1 && f.records[0].natoms == 1 && f.records[0].watoms == 1 );
    CHECK( f.records[0].disposition == 0x2 );

    /* "b1110 1000 ... is a format 3 P-header representing the atoms WWWE" */
    _reset( &f );
    PUMP( &f, 0xe8 );
    CHECK( f.records[0].eatoms == 1 && f.records[0].natoms == 0 && f.records[0].watoms == 3 );
    CHECK( f.records[0].disposition == 0x1 );

    /* Format 3 at its limits; one W, eight W and an E */
    _reset( &f );
    PUMP( &f, 0xa0, 0xfc );
    CHECK( f.records[0].eatoms == 0 && f.records[0].watoms == 1 );
    CHECK( f.records[1].eatoms == 1 && f.records[1].watoms == 8 );

    /* Format 4, Table 7-4; "Format 4 P-header: b10010010" is an E with no cycle boundary. Bit 2 set makes it an N. */
    _reset( &f );
    PUMP( &f, 0x92, 0x96 );
    CHECK( f.callbacks == 2 );
    CHECK( f.records[0].eatoms == 1 && f.records[0].natoms == 0 && f.records[0].watoms == 0 && f.records[0].disposition == 1 );
    CHECK( f.records[1].eatoms == 0 && f.records[1].natoms == 1 && f.records[1].watoms == 0 && f.records[1].disposition == 0 );
    CHECK( !_changed( &f, 0, EV_CH_WATOMS ) );

    /* Format 1 as in Table 7-4, "WE ... b10000100", and format 0, a lone W */
    _reset( &f );
    PUMP( &f, 0x84, 0x80 );
    CHECK( f.records[0].eatoms == 1 && f.records[0].watoms == 1 );
    CHECK( f.records[1].eatoms == 0 && f.records[1].natoms == 0 && f.records[1].watoms == 1 );

    /* Format 2, the other three */
    _reset( &f );
    PUMP( &f, 0x82, 0x86, 0x8e );
    CHECK( f.records[0].eatoms == 2 && f.records[0].disposition == 0x3 && f.records[0].watoms == 1 );
    CHECK( f.records[1].eatoms == 1 && f.records[1].disposition == 0x1 );
    CHECK( f.records[2].eatoms == 0 && f.records[2].natoms == 2 );

    /* Reserved; b10011x10, b101xxx10, b11xxxx10 */
    _reset( &f );
    PUMP( &f, 0x9a, 0xa2, 0xc2 );
    CHECK( f.callbacks == 0 );
    _destroy( &f );
}

/* Figures 7-3 to 7-5, 7-7 to 7-18; every length of packet, in every state, in both encodings */
static void _testBranchAddresses( void )
{
    static const uint32_t targets[] =
    {
        0x00000000, 0x20000104, 0x2000017e, 0x20001ffe, 0x20002000, 0x200fe004, 0x2ff00000, 0x30000000,
        0x08001234, 0xfffffffc, 0x80000000, 0x7ffffffc, 0x12345678, 0xa5a5a5a4, 0x5a5a5a58, 0x00000040
    };
    static const char states[] = { 'T', 'A', 'J' };
    static const uint32_t base = 0x2000a5a4;
    uint8_t packet[8];

    for ( int alt = 0; alt < 2; alt++ )
    {
        for ( unsigned s = 0; s < sizeof( states ); s++ )
        {
            uint32_t align = ( states[s] == 'A' ) ? 3 : ( states[s] == 'T' ) ? 1 : 0;

            for ( unsigned t = 0; t < sizeof( targets ) / sizeof( targets[0] ); t++ )
            {
                for ( unsigned bytes = 1; bytes <= 5; bytes++ )
                {
                    struct fixture f;
                    struct branch b = { .state = states[s], .address = targets[t] &~align, .addressBytes = bytes, .alt = alt };
                    unsigned carried = _bitsCarried( states[s], bytes, alt );
                    uint32_t keep = ( carried >= 32 ) ? 0 : ( 0xffffffffu << carried );

                    /* Bits that are not sent are the same as the last time they were (Table 7-5) */
                    uint32_t want = ( ( base &~align ) & keep ) | ( b.address & ~keep );

                    _start( &f, alt, states[s], base &~align );
                    _pump( &f, packet, _branch( &b, packet ) );
                    CHECK( f.callbacks == 1 );
                    CHECK( _changed( &f, 0, EV_CH_ADDRESS ) );
                    CHECK( !_changed( &f, 0, EV_CH_EX_ENTRY ) );
                    CHECK( f.records[0].addr == want );

                    if ( f.records[0].addr != want )
                    {
                        fprintf( stderr, "  %s encoding, state %c, %u bytes, target %08x; got %08" PRIx64 ", wanted %08x\n",
                                 alt ? "alternative" : "original", states[s], bytes, b.address, f.records[0].addr, want );
                    }

                    /* The next one is relative to this one */
                    _reset( &f );
                    b.address = ( want ^ 0x20 ) &~align;
                    b.addressBytes = 1;
                    _pump( &f, packet, _branch( &b, packet ) );
                    CHECK( f.records[0].addr == ( ( want ^ 0x20 ) &~align ) );
                    _destroy( &f );
                }
            }
        }
    }
}

/* Table 7-6 and "Branch address packets for change of processor state"; the fifth byte says what state it is */
static void _testStateChange( void )
{
    struct fixture f;
    uint8_t packet[8];

    for ( int alt = 0; alt < 2; alt++ )
    {
        /* Thumb to ARM. The address bytes are laid out for the state being entered. */
        _start( &f, alt, 'T', 0x20000102 );
        struct branch b = { .state = 'A', .address = 0x00012344, .addressBytes = 5, .alt = alt };
        _pump( &f, packet, _branch( &b, packet ) );
        CHECK( f.records[0].addr == 0x00012344 );
        CHECK( f.records[0].addrMode == TRACE_ADDRMODE_ARM );
        CHECK( _changed( &f, 0, EV_CH_THUMB ) );

        /* ...and a short packet after that is in ARM layout; Address[7:2] */
        _reset( &f );
        PUMP( &f, 0x13 );
        CHECK( f.records[0].addr == 0x00012324 );

        /* ARM to Jazelle, and back to Thumb */
        _reset( &f );
        b = ( struct branch )
        {
            .state = 'J', .address = 0x00012347, .addressBytes = 5, .alt = alt
        };
        _pump( &f, packet, _branch( &b, packet ) );
        CHECK( f.records[0].addr == 0x00012347 );
        CHECK( f.records[0].addrMode == TRACE_ADDRMODE_JAZELLE );
        CHECK( _changed( &f, 0, EV_CH_JAZELLE ) );

        _reset( &f );
        b = ( struct branch )
        {
            .state = 'T', .address = 0x20000106, .addressBytes = 5, .alt = alt
        };
        _pump( &f, packet, _branch( &b, packet ) );
        CHECK( f.records[0].addr == 0x20000106 );
        CHECK( f.records[0].addrMode == TRACE_ADDRMODE_THUMB );
        CHECK( _changed( &f, 0, EV_CH_JAZELLE ) && _changed( &f, 0, EV_CH_THUMB ) );
        _destroy( &f );
    }
}

/* Figures 7-19 to 7-29 and Table 7-11 */
static void _testExceptions( void )
{
    /* Exception[8:0] from an ARMv7-M processor, and the exception number that it stands for */
    static const struct
    {
        uint16_t code;
        uint16_t number;
    } m[] =
    {
        { 0x001, 17 }, { 0x002, 18 }, { 0x003, 19 }, { 0x007, 23 },          /* IRQ1, IRQ2, IRQ3, IRQ7 */
        { 0x008, 16 },                                                      /* IRQ0 */
        { 0x009, 6 }, { 0x00a, 2 }, { 0x00b, 11 }, { 0x00c, 12 },           /* UsageFault, NMI, SVC, Debug Monitor */
        { 0x00d, 4 }, { 0x00e, 14 }, { 0x00f, 15 },                         /* MemManage, PendSV, SysTick */
        { 0x011, 1 }, { 0x013, 3 }, { 0x015, 5 },                           /* Processor reset, HardFault, BusFault */
        { 0x018, 24 }, { 0x019, 25 }, { 0x038, 56 }, { 0x1fe, 510 }, { 0x1ff, 511 }  /* IRQ8, IRQ9, IRQ40, IRQ494, IRQ495 */
    };
    struct fixture f;
    uint8_t packet[12];

    for ( int alt = 0; alt < 2; alt++ )
    {
        for ( unsigned k = 0; k < sizeof( m ) / sizeof( m[0] ); k++ )
        {
            for ( int cancel = 0; cancel < 2; cancel++ )
            {
                /* The alternative encoding can compress the address of one of these, the original cannot */
                for ( unsigned bytes = alt ? 2 : 5; bytes <= 5; bytes++ )
                {
                    struct branch b = { .state = 'T', .address = 0x200003a0, .addressBytes = bytes, .alt = alt };

                    /* Byte 0; C Alt Can Exception[3:0] NS. Byte 1, if the number needs it; C 0 Hyp Exception[8:4]. */
                    b.info[0] = ( ( m[k].code & 0xf ) << 1 ) | ( cancel ? 0x20 : 0 );
                    b.infoBytes = 1;

                    if ( m[k].code > 0xf )
                    {
                        b.info[0] |= 0x80;
                        b.info[1] = ( m[k].code >> 4 ) & 0x1f;
                        b.infoBytes = 2;
                    }

                    _start( &f, alt, 'T', 0x20000d7e );
                    _pump( &f, packet, _branch( &b, packet ) );
                    CHECK( f.callbacks == 1 );
                    CHECK( _changed( &f, 0, EV_CH_EX_ENTRY ) );
                    CHECK( _changed( &f, 0, EV_CH_ADDRESS ) );
                    CHECK( _changed( &f, 0, EV_CH_CANCELLED ) == ( cancel != 0 ) );
                    CHECK( !_changed( &f, 0, EV_CH_RESUME ) );
                    CHECK( f.records[0].exception == m[k].number );
                    CHECK( f.records[0].addr == 0x200003a0 );

                    if ( f.records[0].exception != m[k].number )
                    {
                        fprintf( stderr, "  code 0x%03x; got %u, wanted %u\n", m[k].code, f.records[0].exception, m[k].number );
                    }

                    /* Whatever comes next is a header */
                    _reset( &f );
                    PUMP( &f, 0x84 );
                    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );
                    _destroy( &f );
                }
            }
        }
    }

    /* Figure 7-28; bytes 0 and 2. An exception of 15 or less that pauses an instruction; Can is 1. */
    _start( &f, true, 'T', 0x20000d7e );
    PUMP( &f, 0xc1, 0x47, 0x80 | 0x20 | ( 0xe << 1 ), 0x40 | 0x5 );
    CHECK( f.callbacks == 1 );
    CHECK( _changed( &f, 0, EV_CH_EX_ENTRY ) && _changed( &f, 0, EV_CH_CANCELLED ) && _changed( &f, 0, EV_CH_RESUME ) );
    CHECK( f.records[0].exception == 14 && f.records[0].resume == 5 );
    CHECK( f.records[0].addr == 0x200003c0 );

    /* ...and the paused instruction being resumed. "No exception occurs in this situation." */
    _reset( &f );
    PUMP( &f, 0xfd, 0x5a, 0x80, 0x40 | 0x5 );
    CHECK( f.callbacks == 1 );
    CHECK( !_changed( &f, 0, EV_CH_EX_ENTRY ) && !_changed( &f, 0, EV_CH_CANCELLED ) );
    CHECK( _changed( &f, 0, EV_CH_RESUME ) && f.records[0].resume == 5 );
    CHECK( f.records[0].addr == 0x20000d7c );

    /* Figure 7-29; all three bytes. IRQ40 pausing an instruction. */
    _reset( &f );
    PUMP( &f, 0xc1, 0x47, 0x80 | 0x20 | ( 0x8 << 1 ), 0x80 | 0x03, 0x40 | 0x2 );
    CHECK( f.callbacks == 1 );
    CHECK( _changed( &f, 0, EV_CH_EX_ENTRY ) && _changed( &f, 0, EV_CH_CANCELLED ) && _changed( &f, 0, EV_CH_RESUME ) );
    CHECK( f.records[0].exception == 56 && f.records[0].resume == 2 );

    /* Figure 7-26, first case; byte 0 alone with no exception, which is how a change of security state is traced */
    _reset( &f );
    PUMP( &f, 0xc1, 0x47, 0x01 );
    CHECK( f.callbacks == 1 );
    CHECK( !_changed( &f, 0, EV_CH_EX_ENTRY ) );
    CHECK( _changed( &f, 0, EV_CH_SECURE ) && f.records[0].nonSecure );
    CHECK( _changed( &f, 0, EV_CH_ADDRESS ) );

    /* The Hyp bit, in byte 1, and AltISA in byte 0 */
    _reset( &f );
    PUMP( &f, 0xc1, 0x47, 0x80 | 0x40 | 0x01, 0x20 );
    CHECK( !_changed( &f, 0, EV_CH_EX_ENTRY ) );
    CHECK( _changed( &f, 0, EV_CH_HYP ) && f.records[0].hyp );
    CHECK( _changed( &f, 0, EV_CH_ALTISA ) && f.records[0].altISA );
    _destroy( &f );

    /* Table 7-12; a processor that is not ARMv7-M. The number is passed on as it is. */
    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, false, false, 0, false, false, false, false );
    _async( &f );
    _isync( &f, 1, 'A', 0x00008000 );
    _reset( &f );
    PUMP( &f, 0x8d, 0x40, 0xe << 1 );
    CHECK( _changed( &f, 0, EV_CH_EX_ENTRY ) && f.records[0].exception == 0xe );
    CHECK( f.records[0].addr == 0x00008018 );
    _destroy( &f );

    /* Figure 7-6 and Tables 7-6, 7-7; the deprecated ARM state form with the exception in the fifth address byte. */
    /* b10EEExxx is the exception, b11EEExxx is the exception cancelling the last instruction. EEE of 001 is IRQ.   */
    for ( int cancel = 0; cancel < 2; cancel++ )
    {
        _raw( &f, false );
        TRACEDecoderSetETM35Capabilities( &f.decoder, false, false, 0, false, false, false, false );
        _async( &f );
        _isync( &f, 1, 'A', 0x00008000 );
        _reset( &f );
        PUMP( &f, 0x80 | ( 0x06 << 1 ) | 1, 0x80, 0x80, 0x80, 0x80 | ( cancel ? 0x40 : 0 ) | ( 1 << 3 ) | 0x7 );
        CHECK( f.callbacks == 1 );
        CHECK( _changed( &f, 0, EV_CH_EX_ENTRY ) );
        CHECK( _changed( &f, 0, EV_CH_CANCELLED ) == ( cancel != 0 ) );
        CHECK( f.records[0].exception == 14 );
        CHECK( f.records[0].addr == 0xe0000018 );
        CHECK( f.records[0].addrMode == TRACE_ADDRMODE_ARM );
        _destroy( &f );
    }
}

/* Figures 7-38 and 7-39 */
static void _testExceptionMarkers( void )
{
    struct fixture f;

    _start( &f, true, 'T', 0x20000000 );

    /* Return from exception; between the P-header for the instruction and the branch to where it goes */
    PUMP( &f, 0x84, 0x76, 0x21 );
    CHECK( f.callbacks == 3 );
    CHECK( _changed( &f, 0, EV_CH_ENATOMS ) );
    CHECK( _changed( &f, 1, EV_CH_EX_EXIT ) && !_changed( &f, 1, EV_CH_ENATOMS ) && !_changed( &f, 1, EV_CH_ADDRESS ) );
    CHECK( _changed( &f, 2, EV_CH_ADDRESS ) && !_changed( &f, 2, EV_CH_EX_EXIT ) );

    /* Exception entry is a marker for data trace to hang on. It is not the exception; that is in the branch packet. */
    _reset( &f );
    PUMP( &f, 0x7e );
    CHECK( f.callbacks == 0 );
    PUMP( &f, 0x84 );
    CHECK( f.callbacks == 1 && !_changed( &f, 0, EV_CH_EX_ENTRY ) );
    _destroy( &f );
}

/* Figures 7-40 and 7-41, and 7.7.3 */
static void _testTimestamps( void )
{
    struct fixture f;

    _start( &f, true, 'T', 0x20000000 );

    PUMP( &f, 0x42, 0x85, 0x01 );
    CHECK( f.callbacks == 1 && _changed( &f, 0, EV_CH_TSTAMP ) && !_changed( &f, 0, EV_CH_CLOCKSPEED ) );
    CHECK( f.records[0].ts == 133 );

    /* Only as many bytes as it takes to cover what has changed; the rest stays as it was */
    _reset( &f );
    PUMP( &f, 0x42, 0x03 );
    CHECK( f.records[0].ts == 131 );

    /* The R bit; clock frequency has changed */
    _reset( &f );
    PUMP( &f, 0x46, 0x04 );
    CHECK( f.records[0].ts == 132 && _changed( &f, 0, EV_CH_CLOCKSPEED ) );

    /* 48 bit, in full; seven bytes, the last with six bits */
    _reset( &f );
    PUMP( &f, 0x42, 0xef, 0x9b, 0xaf, 0xcd, 0xf8, 0xac, 0x12 );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].ts == UINT64_C( 0x496789abcdef ) );
    PUMP( &f, 0x84 );
    CHECK( f.callbacks == 2 && f.records[1].eatoms == 1 );

    /* 64 bit, in full; nine bytes, the last with eight bits and no continuation bit */
    _reset( &f );
    PUMP( &f, 0x42, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff );
    CHECK( f.callbacks == 1 );
    CHECK( f.records[0].ts == UINT64_MAX );

    _reset( &f );
    PUMP( &f, 0x42, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x81, 0x84 );
    CHECK( f.callbacks == 2 );
    CHECK( f.records[0].ts == UINT64_C( 0x8100000000000000 ) );
    CHECK( f.records[1].eatoms == 1 );
    _destroy( &f );

    /* Gray coded (ETMCCER bit 28); binary[n] = XOR(Gray[N:n]). Gray 0b1100 is binary 0b1000. */
    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, true, false, 0, false, false, false, true );
    _async( &f );
    _isync( &f, 1, 'T', 0x20000000 );
    _reset( &f );
    PUMP( &f, 0x42, 0x0c );
    CHECK( f.records[0].ts == 8 );
    _reset( &f );
    PUMP( &f, 0x42, 0x0d );
    CHECK( f.records[0].ts == 9 );
    _destroy( &f );
}

/* Figure 7-1 */
static void _testCycleCount( void )
{
    struct fixture f;

    _start( &f, true, 'T', 0x20000000 );
    PUMP( &f, 0x04, 0x85, 0x01 );
    CHECK( f.callbacks == 1 && _changed( &f, 0, EV_CH_CYCLECOUNT ) );
    CHECK( f.records[0].cycleCount == 133 );

    /* "A cycle count of zero indicates a counter overflow. When this is encountered, the length of the gap is unknown." */
    _reset( &f );
    PUMP( &f, 0x04, 0x00 );
    CHECK( f.records[0].cycleCount == COUNT_UNKNOWN );

    /* Five bytes at most; the top of the last is reserved and can be ignored */
    _reset( &f );
    PUMP( &f, 0x04, 0xff, 0xff, 0xff, 0xff, 0x7f, 0x84 );
    CHECK( f.callbacks == 2 );
    CHECK( f.records[0].cycleCount == 0xffffffff );
    CHECK( f.records[1].eatoms == 1 );
    _destroy( &f );
}

/* Figures 7-31, 7-47, 7-48 */
static void _testOtherPackets( void )
{
    struct fixture f;

    _start( &f, true, 'T', 0x20000000 );

    /* VMID */
    PUMP( &f, 0x3c, 0x5a );
    CHECK( f.callbacks == 1 && _changed( &f, 0, EV_CH_VMID ) && f.records[0].vmid == 0x5a );

    /* Trigger */
    _reset( &f );
    PUMP( &f, 0x0c );
    CHECK( f.callbacks == 1 && _changed( &f, 0, EV_CH_TRIGGER ) );

    /* "The Ignore packet header has no effect" */
    _reset( &f );
    PUMP( &f, 0x66, 0x66, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );
    _destroy( &f );
}

/* 7.4; data packets are not decoded, but each has to be stepped over for what follows to be found */
static void _testDataPackets( void )
{
    struct fixture f;

    /* Data address and data value tracing both on */
    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, false, false, 0, true, true, false, false );
    _async( &f );
    _isync( &f, 1, 'A', 0x00008000 );
    _reset( &f );

    /* Figure 7-32, Normal data; address expected (two bytes of it), four bytes of value. The value is one */
    /* that would be taken for headers if it were not stepped over.                                         */
    PUMP( &f, 0x2e, 0x84, 0x08, 0x08, 0x21, 0x84, 0x70, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );

    /* ...with a full five byte address and a two byte value, and with no address and a one byte value */
    _reset( &f );
    PUMP( &f, 0x2a, 0x84, 0x84, 0x84, 0x84, 0x84, 0x08, 0x08, 0x06, 0x84, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );

    /* ...and with a value of zero, for which there are no value bytes */
    _reset( &f );
    PUMP( &f, 0x02, 0x84 );
    CHECK( f.callbacks == 1 );

    /* Figure 7-33, Out-of-order placeholder, tag 2, with address; never has a value */
    _reset( &f );
    PUMP( &f, 0x78, 0x84, 0x08, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );

    /* Figure 7-34, Out-of-order data, tag 2, two byte value; never has an address */
    _reset( &f );
    PUMP( &f, 0x48, 0x08, 0x08, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );

    /* Figure 7-35, Value not traced, with address */
    _reset( &f );
    PUMP( &f, 0x7a, 0x84, 0x84, 0x08, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );

    /* Figures 7-36 and 7-37, Data suppressed and Store failed; a header and nothing else */
    _reset( &f );
    PUMP( &f, 0x62, 0x50, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );
    _destroy( &f );

    /* Address tracing off; "the A bit must be ignored and an address is not present" */
    _raw( &f, true );
    TRACEDecoderSetETM35Capabilities( &f.decoder, false, false, 0, false, true, false, false );
    _async( &f );
    _isync( &f, 1, 'A', 0x00008000 );
    _reset( &f );
    PUMP( &f, 0x26, 0x08, 0x84 );
    CHECK( f.callbacks == 1 && f.records[0].eatoms == 1 );
    _destroy( &f );
}

/* Table 7-1; headers that are reserved. The length of such a packet cannot be known. */
static void _testReserved( void )
{
    static const uint8_t reserved[] = { 0x12, 0x10, 0x30, 0x38, 0x52, 0x4a, 0x72, 0x6e };
    struct fixture f;

    for ( unsigned k = 0; k < sizeof( reserved ); k++ )
    {
        _start( &f, true, 'T', 0x20000000 );
        PUMP( &f, reserved[k] );

        /* It is said, once, that what was being followed has been lost */
        CHECK( f.callbacks == 1 );
        CHECK( _changed( &f, 0, EV_CH_DISCARD ) );
        CHECK( !TRACEDecoderIsSynced( &f.decoder ) );

        /* ...and nothing more is made of the trace */
        _reset( &f );
        PUMP( &f, 0x84, 0x21, 0x0c );
        CHECK( f.callbacks == 0 );

        /* ...until it synchronises again */
        _async( &f );
        PUMP( &f, 0x84 );
        CHECK( f.callbacks == 0 );
        _isync( &f, 0, 'T', 0x20000200 );
        CHECK( f.callbacks == 1 );
        CHECK( _changed( &f, 0, EV_CH_TRACESTART ) && f.records[0].addr == 0x20000200 );
        _destroy( &f );
    }
}

int main( void )
{
    _testSynchronisation();
    _testISync();
    _testISyncCycleCount();
    _testISyncLSiP();
    _testPHeaders();
    _testPHeadersCycleAccurate();
    _testBranchAddresses();
    _testStateChange();
    _testExceptions();
    _testExceptionMarkers();
    _testTimestamps();
    _testCycleCount();
    _testOtherPackets();
    _testDataPackets();
    _testReserved();

    if ( failures )
    {
        fprintf( stderr, "test_etm35: %d of %d checks failed\n", failures, checks );
        return 1;
    }

    printf( "test_etm35: all %d checks passed\n", checks );
    return 0;
}
