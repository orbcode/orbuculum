/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * ETM3.5 TRACE Decoder Module
 * ===========================
 *
 * Implementation of ETMv3 instruction trace decode according to Chapter 7 (ETMv3 Signal Protocol) of the
 * Embedded Trace Macrocell Architecture Specification, ARM IHI0014Q. Section, figure and table numbers
 * in the comments are from that document.
 *
 * Data trace is not decoded. Data packets are recognised and stepped over, which takes knowing whether the
 * trace source was set to trace data addresses and data values (see ETM35DecoderConfigure).
 */

#include <string.h>
#include <assert.h>
#include <stdlib.h>
#include <inttypes.h>
#include "msgDecoder.h"
#include "traceDecoder.h"
#include "generics.h"

/* Internal states of the protocol machine */
enum TRACE_ETM35protoState
{
    TRACE_UNSYNCED,
    TRACE_IDLE,
    TRACE_COLLECT_BA,
    TRACE_COLLECT_EXCEPTION,
    TRACE_GET_CONTEXTBYTE,
    TRACE_GET_INFOBYTE,
    TRACE_GET_IADDRESS,
    TRACE_GET_LSIP_ADDRESS,
    TRACE_GET_ICYCLECOUNT,
    TRACE_GET_CYCLECOUNT,
    TRACE_GET_VMID,
    TRACE_GET_TSTAMP,
    TRACE_GET_CONTEXTID,
    TRACE_SKIP_DATA_ADDRESS,
    TRACE_SKIP_DATA_VALUE
};

static const char *_protoStateName[] =
{
    "UNSYNCED",         "IDLE",              "COLLECT_BA",       "COLLECT_EXCEPTION",
    "WAIT_CONTEXTBYTE", "WAIT_INFOBYTE",     "WAIT_IADDRESS",    "WAIT_LSIP_ADDRESS",
    "WAIT_ICYCLECOUNT", "WAIT_CYCLECOUNT",   "GET_VMID",         "GET_TSTAMP",
    "GET_CONTEXTID",    "SKIP_DATA_ADDRESS", "SKIP_DATA_VALUE"
};

#define MAX_ADDRESS_BYTES (5)

/* Exception[8:0] in a branch packet from an ARMv7-M processor (Table 7-11) as the ARMv7-M exception number. */
/* 0x018 upwards are IRQ8 upwards, for which the two are the same thing.                                     */
static const uint8_t _mExceptionNumber[0x18] =
{
    0,  17, 18, 19, 20, 21, 22, 23,      /* None, IRQ1..IRQ7                                    */
    16, 6,  2,  11, 12, 4,  14, 15,      /* IRQ0, UsageFault, NMI, SVC, DebugMon, MemManage, PendSV, SysTick */
    0,  1,  0,  3,  0,  5,  0,  0        /* Reserved, Reset, Reserved, HardFault, Reserved, BusFault, Reserved, Reserved */
};

/* EEE in the deprecated ARM state branch with exception (Table 7-7) as Exception[3:0] of Table 7-12 */
static const uint8_t _legacyException[8] = { 13, 14, 0, 0, 5, 15, 4, 1 };

struct ETM35DecodeState
{
    struct TRACEDecoderEngine e;         /* Must be first to allow object method access */
    enum TRACE_ETM35protoState p;        /* Current state of the receiver */

    /* What the trace source is, and how it has been set up */
    bool usingAltAddrEncode;             /* Set if the alternative (ETMv3.4 onwards) branch address encoding is used (ETMIDR bit 20) */
    bool mProfile;                       /* Source is an ARMv7-M processor; exception numbers are per Table 7-11 */
    bool cycleAccurate;                  /* Cycle-accurate mode (ETMCR bit 12), which changes what P-headers mean */
    bool dataOnlyMode;                   /* If we are only tracing data, not instructions (ETMCR bit 20) */
    bool dataAddress;                    /* Data address tracing is on (ETMCR bit 3) */
    bool dataValue;                      /* Data value tracing is on (ETMCR bit 2) */
    bool tsGray;                         /* Timestamps are Gray coded (ETMCCER bit 28) */
    uint8_t contextBytes;                /* How many context ID bytes we are using (ETMCR bits 15:14) */

    /* Purely internal matters.... */
    /* --------------------------- */
    uint64_t tsConstruct;                /* Timestamp, as last given */
    uint64_t tsValue;                    /* Bits of timestamp in the packet being collected */
    uint32_t asyncCount;                 /* Count of 0's in preparation for ASYNC recognition */
    uint32_t addrConstruct;              /* Address as last given in a branch or I-sync packet */
    uint32_t byteCount;                  /* How many bytes of this packet do we have? */
    uint32_t cycleConstruct;             /* Cycle count under construction */
    uint32_t contextConstruct;           /* Context under construction */
    uint32_t dataValueBytes;             /* Bytes of data value to step over once the data address is done with */
    uint8_t raw[MAX_ADDRESS_BYTES];      /* Address bytes of the branch packet being collected */
    uint8_t exceptionByte0;              /* Exception information byte 0 of the branch packet being collected */
    uint16_t exceptionCode;              /* Exception[8:0] of the branch packet being collected */
    bool rxedISYNC;                      /* Indicator that we're fully synced */
    bool iSyncIsLSiP;                    /* The I-sync being collected is a Load/Store in Progress one */
    bool iSyncHasCycles;                 /* The I-sync being collected came with a cycle count */
    enum Reason iSyncReason;             /* ...and why it was sent */
};

#define DEBUG(...) { if ( cpu->report ) cpu->report( V_DEBUG, __VA_ARGS__); }
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Internal routines - decoder support
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================

static void _stateChange( struct TRACECPUState *cpu, enum TRACEchanges c )
{
    cpu->changeRecord |= ( UINT64_C( 1 ) << c );
}
// ====================================================================================================
static void _setMode( struct TRACECPUState *cpu, enum Mode m )

/* Instruction set state, as given by the fifth byte of a branch address or by an I-sync */

{
    bool thumb = ( m == TRACE_ADDRMODE_THUMB );
    bool jazelle = ( m == TRACE_ADDRMODE_JAZELLE );

    if ( cpu->thumb != thumb )
    {
        cpu->thumb = thumb;
        _stateChange( cpu, EV_CH_THUMB );
    }

    if ( cpu->jazelle != jazelle )
    {
        cpu->jazelle = jazelle;
        _stateChange( cpu, EV_CH_JAZELLE );
    }

    cpu->addrMode = m;
}
// ====================================================================================================
static bool _branchAddress( struct ETM35DecodeState *j, struct TRACECPUState *cpu )

/* All of the address bytes of a branch packet have arrived (Figures 7-3 to 7-24). Work out the address. */
/* Returns true if the packet was one of the deprecated ones with the exception in the fifth byte.       */

{
    uint64_t v = ( j->raw[0] >> 1 ) & 0x3f;
    uint32_t bits = 6;
    uint32_t n = j->byteCount;
    enum Mode mode = cpu->addrMode;
    bool legacyException = false;

    for ( uint32_t k = 1; k < n; k++ )
    {
        uint8_t c = j->raw[k];
        uint32_t w;
        uint32_t field;

        if ( k == MAX_ADDRESS_BYTES - 1 )
        {
            /* The fifth byte is the same in both encodings, and says what the instruction set state is (Table 7-6) */
            if ( c & 0x80 )
            {
                /* Exception executed in ARM state, with the exception in this byte (Figure 7-6) */
                legacyException = true;
                mode = TRACE_ADDRMODE_ARM;
                w = 3;
            }
            else if ( c & 0x20 )
            {
                mode = TRACE_ADDRMODE_JAZELLE;
                w = 5;
            }
            else if ( c & 0x10 )
            {
                mode = TRACE_ADDRMODE_THUMB;
                w = 4;
            }
            else if ( c & 0x08 )
            {
                mode = TRACE_ADDRMODE_ARM;
                w = 3;
            }
            else
            {
                /* Reserved. Carry on in the state we were in. */
                DEBUG( "Reserved fifth address byte %02x" EOL, c );
                w = ( mode == TRACE_ADDRMODE_ARM ) ? 3 : ( mode == TRACE_ADDRMODE_THUMB ) ? 4 : 5;
            }

            field = c & ( ( 1 << w ) - 1 );
        }
        else if ( ( k == n - 1 ) && ( j->usingAltAddrEncode ) )
        {
            /* Alternative encoding; the last byte has bit 6 for something else (Table 7-8) */
            w = 6;
            field = c & 0x3f;
        }
        else
        {
            w = 7;
            field = c & 0x7f;
        }

        v |= ( ( uint64_t )field ) << bits;
        bits += w;
    }

    /* Bits that were not sent keep the value given by the last branch or I-sync packet (Table 7-5).                  */
    /* Where the bits that were sent go depends on the alignment of the instruction set.                              */
    uint32_t shift = ( mode == TRACE_ADDRMODE_ARM ) ? 2 : ( mode == TRACE_ADDRMODE_THUMB ) ? 1 : 0;
    uint64_t mask = ( ( UINT64_C( 1 ) << bits ) - 1 ) << shift;

    j->addrConstruct = ( uint32_t )( ( j->addrConstruct & ~mask ) | ( ( v << shift ) & mask ) );

    /* Bits below the alignment are not there to be sent, and may be left over from a state that had them */
    j->addrConstruct &= ~( ( UINT32_C( 1 ) << shift ) - 1 );

    if ( n == MAX_ADDRESS_BYTES )
    {
        _setMode( cpu, mode );
    }

    cpu->addr = j->addrConstruct;
    _stateChange( cpu, EV_CH_ADDRESS );
    return legacyException;
}
// ====================================================================================================
static void _exception( struct ETM35DecodeState *j, struct TRACECPUState *cpu, bool cancel )

/* A branch packet that came with exception information is complete */

{
    if ( j->exceptionCode )
    {
        if ( j->mProfile )
        {
            cpu->exception = ( j->exceptionCode < 0x18 ) ? _mExceptionNumber[j->exceptionCode] : j->exceptionCode;
        }
        else
        {
            cpu->exception = j->exceptionCode;
        }

        _stateChange( cpu, EV_CH_EX_ENTRY );
    }

    /* The most recently traced instruction did not happen. This can be so with no exception; an instruction paused... */
    if ( cancel )
    {
        _stateChange( cpu, EV_CH_CANCELLED );
    }

    /* ...and that was paused or resumed has no exception number of its own */
    if ( cpu->resume )
    {
        _stateChange( cpu, EV_CH_RESUME );
    }

    DEBUG( "Branch to 0x%08" PRIx64 " exception code 0x%x%s%s" EOL, cpu->addr, j->exceptionCode, cancel ? ", last instruction cancelled" : "",
           cpu->resume ? ", resume" : "" );
}
// ====================================================================================================
static void _iSyncDone( struct ETM35DecodeState *j, struct TRACECPUState *cpu )

/* An I-sync packet is complete. Say why it was sent (Table 7-21). */

{
    if ( cpu->reason != j->iSyncReason )
    {
        cpu->reason = j->iSyncReason;
        _stateChange( cpu, EV_CH_REASON );
    }

    if ( j->iSyncReason == TRACE_REASON_TRACEOVF )
    {
        /* Trace was lost between whatever came before this and here */
        cpu->overflows++;
        _stateChange( cpu, EV_CH_OVERFLOW );
    }
    else if ( ( j->iSyncReason != TRACE_REASON_PERIODIC ) || ( !j->rxedISYNC ) )
    {
        /* Trace was off before this, or this is where we came in */
        _stateChange( cpu, EV_CH_TRACESTART );
    }

    if ( j->iSyncHasCycles )
    {
        /* A count of zero is the counter having overflowed, and in ETMv3.5 no count is available after trace is lost */
        cpu->cycleCount = ( ( !j->cycleConstruct ) || ( j->iSyncReason == TRACE_REASON_TRACEOVF ) ) ? COUNT_UNKNOWN : j->cycleConstruct;
        _stateChange( cpu, EV_CH_CYCLECOUNT );
    }

    j->rxedISYNC = true;
}
// ====================================================================================================
static uint64_t _fromGray( uint64_t g )

{
    for ( uint32_t s = 1; s < 64; s <<= 1 )
    {
        g ^= g >> s;
    }

    return g;
}
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Externally available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
static bool _pumpAction( struct TRACEDecoderEngine *e, struct TRACECPUState *cpu, uint8_t c )

/* Pump next byte into the protocol decoder */

{
    struct ETM35DecodeState *j = ( struct ETM35DecodeState * )e;
    enum TRACE_ETM35protoState newState = j->p;
    enum TRACEDecoderPumpEvent retVal = TRACE_EV_NONE;
    bool wasSynced = j->rxedISYNC;

    /* Perform A-sync accumulation check; five or more zeros, then 0x80. Nothing else in the trace can look like that (7.10.4). */
    if ( ( j->asyncCount >= 5 ) && ( c == 0x80 ) )
    {
        DEBUG( "A-Sync Accumulation complete" EOL );
        j->asyncCount = 0;
        newState = TRACE_IDLE;
    }
    else
    {
        j->asyncCount = c ? 0 : j->asyncCount + 1;

        switch ( j->p )
        {
            // -----------------------------------------------------
            case TRACE_UNSYNCED:
                break;

            // -----------------------------------------------------

            case TRACE_IDLE:

                // *************************************************
                // ************** BRANCH PACKET ********************
                // *************************************************
                if ( c & 0b1 )
                {
                    j->raw[0] = c;
                    j->byteCount = 1;

                    if ( c & 0x80 )
                    {
                        newState = TRACE_COLLECT_BA;
                    }
                    else
                    {
                        /* This is the whole of it */
                        _branchAddress( j, cpu );
                        DEBUG( "Branch to %08" PRIx64 EOL, cpu->addr );
                        retVal = TRACE_EV_MSG_RXED;
                    }

                    break;
                }

                // *************************************************
                // ************** A-SYNC PACKET ********************
                // *************************************************
                if ( c == 0b00000000 )
                {
                    break;
                }

                // *************************************************
                // ************ CYCLECOUNT PACKET ******************
                // *************************************************
                if ( c == 0b00000100 )
                {
                    DEBUG( "CYCCNT " EOL );
                    j->byteCount = 0;
                    j->cycleConstruct = 0;
                    newState = TRACE_GET_CYCLECOUNT;
                    break;
                }

                // *************************************************
                // ************** ISYNC PACKETS ********************
                // *************************************************
                if ( ( c == 0b00001000 ) || ( c == 0b01110000 ) )
                {
                    /* We do not start reporting data until a valid I-sync has been received */
                    if ( !j->rxedISYNC )
                    {
                        DEBUG( "Initial ISYNC" );
                        cpu->changeRecord = 0;
                    }

                    j->byteCount = 0;
                    j->contextConstruct = 0;
                    j->cycleConstruct = 0;
                    j->iSyncHasCycles = ( c == 0b01110000 );

                    if ( j->iSyncHasCycles )
                    {
                        /* I-sync with cycle count; the count comes first (Figure 7-43) */
                        DEBUG( "ISYNC+CYCCNT " EOL );
                        newState = TRACE_GET_ICYCLECOUNT;
                    }
                    else
                    {
                        DEBUG( "Normal ISYNC " EOL );
                        newState = j->contextBytes ? TRACE_GET_CONTEXTBYTE : TRACE_GET_INFOBYTE;
                    }

                    break;
                }

                // *************************************************
                // ************** TRIGGER PACKET *******************
                // *************************************************
                if ( c == 0b00001100 )
                {
                    DEBUG( "TRIGGER " EOL );
                    _stateChange( cpu, EV_CH_TRIGGER );
                    retVal = TRACE_EV_MSG_RXED;
                    break;
                }

                // *************************************************
                // **************** VMID PACKET ********************
                // *************************************************
                if ( c == 0b00111100 )
                {
                    DEBUG( "VMID " EOL );
                    newState = TRACE_GET_VMID;
                    break;
                }

                // *************************************************
                // *********** TIMESTAMP PACKET ********************
                // *************************************************
                if ( ( c & 0b11111011 ) == 0b01000010 )
                {
                    DEBUG( "TS " EOL );
                    newState = TRACE_GET_TSTAMP;

                    if ( ( c & ( 1 << 2 ) ) != 0 )
                    {
                        _stateChange( cpu, EV_CH_CLOCKSPEED );
                    }

                    j->byteCount = 0;
                    j->tsValue = 0;
                    break;
                }

                // *************************************************
                // ************** IGNORE PACKET ********************
                // *************************************************
                if ( c == 0b01100110 )
                {
                    DEBUG( "Ignore Packet" EOL );
                    break;
                }

                // *************************************************
                // ************ CONTEXTID PACKET *******************
                // *************************************************
                if ( ( c == 0b01101110 ) && ( j->contextBytes ) )
                {
                    DEBUG( "CONTEXTID " EOL );
                    newState = TRACE_GET_CONTEXTID;
                    j->contextConstruct = 0;
                    j->byteCount = 0;
                    break;
                }

                // *************************************************
                // ******** EXCEPTION EXIT PACKET ******************
                // *************************************************
                if ( c == 0b01110110 )
                {
                    /* The instruction just traced caused a return from an exception (7.5.4, 7.6) */
                    DEBUG( "EXCEPT-EXIT " EOL );
                    _stateChange( cpu, EV_CH_EX_EXIT );
                    retVal = TRACE_EV_MSG_RXED;
                    break;
                }

                // *************************************************
                // ******** EXCEPTION ENTRY PACKET *****************
                // *************************************************
                if ( c == 0b01111110 )
                {
                    /* Only used with data tracing, as something for the data of the stack push to belong to (7.5.3). */
                    /* The exception itself is in the branch packet that follows, so there is nothing to say here.    */
                    DEBUG( "EXCEPT-ENTRY (data marker)" EOL );
                    break;
                }

                // *************************************************
                // ************** P-HEADER PACKET ******************
                // *************************************************
                if ( ( c & 0b10000001 ) == 0b10000000 )
                {
                    cpu->eatoms = cpu->natoms = cpu->watoms = 0;
                    cpu->disposition = 0;

                    if ( !j->cycleAccurate )
                    {
                        if ( ( c & 0b10000011 ) == 0b10000000 )
                        {
                            /* Format-1 P-header; 0-15 E, then 0-1 N (Table 7-2) */
                            cpu->eatoms = ( c & 0x3C ) >> 2;
                            cpu->natoms = ( c & ( 1 << 6 ) ) ? 1 : 0;
                            cpu->instCount += cpu->eatoms + cpu->natoms;

                            /* Put a 1 in each element of disposition if was executed */
                            cpu->disposition = ( UINT64_C( 1 ) << cpu->eatoms ) - 1;
                            _stateChange( cpu, EV_CH_ENATOMS );
                            retVal = TRACE_EV_MSG_RXED;
                            DEBUG( "PHdr FMT1 (%02x E=%" PRIu32 ", N=%" PRIu32 ")" EOL, c, cpu->eatoms, cpu->natoms );
                            break;
                        }

                        if ( ( c & 0b11110011 ) == 0b10000010 )
                        {
                            /* Format-2 P-header; two instructions, bit 3 for the first and bit 2 for the second, set for N */
                            cpu->eatoms = ( ( c & ( 1 << 2 ) ) == 0 ) + ( ( c & ( 1 << 3 ) ) == 0 );
                            cpu->natoms = 2 - cpu->eatoms;

                            cpu->disposition = ( ( c & ( 1 << 3 ) ) == 0 ) |
                                               ( ( ( c & ( 1 << 2 ) ) == 0 ) << 1 );

                            _stateChange( cpu, EV_CH_ENATOMS );
                            cpu->instCount += cpu->eatoms + cpu->natoms;
                            retVal = TRACE_EV_MSG_RXED;

                            DEBUG( "PHdr FMT2 (E=%" PRIu32 ", N=%" PRIu32 ")" EOL, cpu->eatoms, cpu->natoms );
                            break;
                        }

                        DEBUG( "Reserved P-Header (%02X)" EOL, c );
                    }
                    else
                    {
                        if ( c == 0b10000000 )
                        {
                            /* Format 0 cycle-accurate P-header; W (ETMv3.0 only) */
                            cpu->watoms = 1;
                            _stateChange( cpu, EV_CH_ENATOMS );
                            _stateChange( cpu, EV_CH_WATOMS );
                            retVal = TRACE_EV_MSG_RXED;

                            DEBUG( "CA PHdr FMT0 (W=%d)" EOL, cpu->watoms );
                            break;
                        }

                        if ( ( c & 0b10100011 ) == 0b10000000 )
                        {
                            /* Format 1 cycle-accurate P-header; 0-7 WE, then 0-1 WN (Table 7-3) */
                            cpu->eatoms = ( c & 0x1c ) >> 2;
                            cpu->natoms = ( c & 0x40 ) != 0;
                            cpu->watoms = cpu->eatoms + cpu->natoms;
                            cpu->instCount += cpu->eatoms + cpu->natoms;
                            cpu->disposition = ( UINT64_C( 1 ) << cpu->eatoms ) - 1;
                            _stateChange( cpu, EV_CH_ENATOMS );
                            _stateChange( cpu, EV_CH_WATOMS );
                            retVal = TRACE_EV_MSG_RXED;

                            DEBUG( "CA PHdr FMT1 (E=%" PRIu32 ", N=%" PRIu32 ")" EOL, cpu->eatoms, cpu->natoms );
                            break;
                        }

                        if ( ( c & 0b11110011 ) == 0b10000010 )
                        {
                            /* Format 2 cycle-accurate P-header; W, then two instructions as for the format 2 above */
                            cpu->eatoms = ( ( c & ( 1 << 2 ) ) == 0 ) + ( ( c & ( 1 << 3 ) ) == 0 );
                            cpu->natoms = 2 - cpu->eatoms;
                            cpu->watoms = 1;
                            cpu->instCount += cpu->eatoms + cpu->natoms;
                            cpu->disposition = ( ( c & ( 1 << 3 ) ) == 0 ) |
                                               ( ( ( c & ( 1 << 2 ) ) == 0 ) << 1 );
                            _stateChange( cpu, EV_CH_ENATOMS );
                            _stateChange( cpu, EV_CH_WATOMS );
                            retVal = TRACE_EV_MSG_RXED;

                            DEBUG( "CA PHdr FMT2 (E=%" PRIu32 ", N=%" PRIu32 ", W=1)" EOL, cpu->eatoms, cpu->natoms );
                            break;
                        }

                        if ( ( c & 0b10100011 ) == 0b10100000 )
                        {
                            /* Format 3 cycle-accurate P-header; 1-8 W, then 0-1 E. The count field is one less than the count. */
                            cpu->eatoms = ( c & 0x40 ) != 0;
                            cpu->watoms = ( ( c & 0x1c ) >> 2 ) + 1;
                            cpu->instCount += cpu->eatoms;
                            /* Either 1 or 0 eatoms */
                            cpu->disposition = cpu->eatoms;
                            _stateChange( cpu, EV_CH_ENATOMS );
                            _stateChange( cpu, EV_CH_WATOMS );
                            retVal = TRACE_EV_MSG_RXED;

                            DEBUG( "CA PHdr FMT3 (E=%" PRIu32 ", N=%" PRIu32 " W=%d)" EOL, cpu->eatoms, cpu->natoms, cpu->watoms );
                            break;
                        }

                        if ( ( c & 0b11111011 ) == 0b10010010 )
                        {
                            /* Format 4 cycle-accurate P-header; one instruction and no cycle boundary. Bit 2 is set for N. */
                            cpu->eatoms = ( c & 0x4 ) == 0;
                            cpu->natoms = ( c & 0x4 ) != 0;
                            cpu->instCount += 1;

                            /* Either 1 or 0 eatoms */
                            cpu->disposition = cpu->eatoms;
                            _stateChange( cpu, EV_CH_ENATOMS );
                            retVal = TRACE_EV_MSG_RXED;

                            DEBUG( "CA PHdr FMT4 (E=%" PRIu32 ", N=%" PRIu32 " W=%d)" EOL, cpu->eatoms, cpu->natoms, cpu->watoms );
                            break;
                        }

                        DEBUG( "Reserved Cycle-accurate P-Header (%02X)" EOL, c );
                    }

                    break;
                }

                // *************************************************
                // ************** DATA PACKETS *********************
                // *************************************************
                /* None of these are decoded, but they have to be stepped over. How long they are depends on what the */
                /* trace source has been set to put in them (7.4).                                                    */
                if ( ( c == 0b01010000 ) || ( c == 0b01100010 ) )
                {
                    DEBUG( "%s" EOL, ( c == 0b01010000 ) ? "Store failed" : "Data suppressed" );
                    break;
                }

                if ( ( ( ( c & 0b11010011 ) == 0b00000010 ) ) ||                        /* Normal data          b00A0SS10 */
                        ( ( ( c & 0b10010011 ) == 0b00000000 ) && ( c & 0b01100000 ) ) ||  /* Out-of-order data    b0TT0SS00 */
                        ( ( ( c & 0b11010011 ) == 0b01010000 ) && ( c & 0b00001100 ) ) ||  /* Out-of-order placeholder b01A1TT00 */
                        ( ( c & 0b11101111 ) == 0b01101010 ) )                             /* Value not traced     b011A1010 */
                {
                    bool placeholder = ( ( c & 0b11010011 ) == 0b01010000 );
                    bool notTraced = ( ( c & 0b11101111 ) == 0b01101010 );
                    bool oooData = ( ( c & 0b10010011 ) == 0b00000000 );
                    bool address = ( !oooData ) && ( j->dataAddress ) && ( c & ( notTraced ? 0b00010000 : 0b00100000 ) );

                    /* Size of the value; nothing, one, two or four bytes (Table 7-17) */
                    j->dataValueBytes = ( placeholder || notTraced || !j->dataValue ) ? 0 : ( ( uint8_t[] )
                    {
                        0, 1, 2, 4
                    } )[( c >> 2 ) & 3];

                    j->byteCount = 0;
                    DEBUG( "Data packet %02x, not decoded" EOL, c );

                    if ( address )
                    {
                        newState = TRACE_SKIP_DATA_ADDRESS;
                    }
                    else if ( j->dataValueBytes )
                    {
                        newState = TRACE_SKIP_DATA_VALUE;
                    }

                    break;
                }

                // *************************************************
                // ************** ANYTHING ELSE ********************
                // *************************************************
                /* A reserved header, or one that the trace source as described to us cannot have sent. Either way there */
                /* is no way to know how long the packet is, so the trace cannot be decoded until it synchronises again. */
                DEBUG( "Unknown header %02x, synchronisation lost" EOL, c );
                newState = TRACE_UNSYNCED;
                j->rxedISYNC = false;
                cpu->changeRecord = 0;
                _stateChange( cpu, EV_CH_DISCARD );
                retVal = TRACE_EV_UNSYNCED;
                break;


            // -----------------------------------------------------
            // ADDRESS COLLECTION RELATED ACTIVITIES
            // -----------------------------------------------------

            case TRACE_GET_LSIP_ADDRESS: /* Address of the instruction now executing, after an LSiP I-sync. In branch packet format. */
            case TRACE_COLLECT_BA:       /* Collecting a branch address */
                {
                    bool last;
                    bool X = false;          /* Is there exception information following address */

                    if ( ( j->p == TRACE_GET_LSIP_ADDRESS ) && ( !j->byteCount ) )
                    {
                        /* The first byte, which for a branch packet is dealt with as a header */
                        j->raw[0] = c;
                        j->byteCount = 1;
                        last = !( c & 0x80 );
                    }
                    else
                    {
                        j->raw[j->byteCount++] = c;

                        if ( j->byteCount == MAX_ADDRESS_BYTES )
                        {
                            /* Bit 7 set in the fifth byte is the deprecated form with the exception in this byte, which ends here. */
                            /* Otherwise bit 6 says if Exception Information Bytes follow, in either encoding (Table 7-6).          */
                            last = true;
                            X = ( !( c & 0x80 ) ) && ( c & 0x40 );
                        }
                        else
                        {
                            last = !( c & 0x80 );

                            /* In the alternative encoding bit 6 of the last byte says if Exception Information Bytes follow. */
                            /* In the original one they can only follow a fifth byte, and bit 6 here is part of the address.  */
                            X = last && ( j->usingAltAddrEncode ) && ( c & 0x40 );
                        }
                    }

                    if ( !last )
                    {
                        newState = ( j->p == TRACE_GET_LSIP_ADDRESS ) ? TRACE_GET_LSIP_ADDRESS : TRACE_COLLECT_BA;
                        break;
                    }

                    if ( _branchAddress( j, cpu ) )
                    {
                        /* Exception in ARM state, the deprecated way; b1 Can EEE Address[31:29] */
                        j->exceptionCode = _legacyException[( c >> 3 ) & 0x07];
                        cpu->resume = 0;
                        _exception( j, cpu, ( c & 0x40 ) != 0 );
                        newState = TRACE_IDLE;
                        retVal = TRACE_EV_MSG_RXED;
                    }
                    else if ( X )
                    {
                        /* This packet also contains exception information, so collect it */
                        j->byteCount = 0; /* Used as a flag of which byte of exception we are collecting */
                        j->exceptionCode = 0;
                        cpu->resume = 0;
                        newState = TRACE_COLLECT_EXCEPTION;
                    }
                    else
                    {
                        /* This packet is complete, so can return it */
                        newState = TRACE_IDLE;
                        retVal = TRACE_EV_MSG_RXED;
                        DEBUG( "Branch to %08" PRIx64 EOL, cpu->addr );
                    }

                    break;
                }

            // -----------------------------------------------------

            case TRACE_COLLECT_EXCEPTION: /* Collecting exception information (Figure 7-25) */
                {
                    bool more;

                    if ( j->byteCount == 0 )
                    {
                        /* Exception information byte 0; C Alt Can Exception[3:0] NS */
                        j->exceptionByte0 = c;
                        j->exceptionCode = ( c >> 1 ) & 0x0f;

                        if ( ( ( c & ( 1 << 0 ) ) != 0 ) != cpu->nonSecure )
                        {
                            cpu->nonSecure = ( ( c & ( 1 << 0 ) ) != 0 );
                            _stateChange( cpu, EV_CH_SECURE );
                        }

                        if ( cpu->altISA != ( ( c & ( 1 << 6 ) ) != 0 ) )
                        {
                            cpu->altISA = ( ( c & ( 1 << 6 ) ) != 0 );
                            _stateChange( cpu, EV_CH_ALTISA );
                        }

                        more = ( c & 0x80 ) != 0;
                    }
                    else if ( !( c & 0x40 ) )
                    {
                        /* Exception information byte 1, which is the one with bit 6 clear; C 0 Hyp Exception[8:4] */
                        j->exceptionCode |= ( c & 0x1f ) << 4;

                        if ( cpu->hyp != ( ( c & ( 1 << 5 ) ) != 0 ) )
                        {
                            cpu->hyp = ( ( c & ( 1 << 5 ) ) != 0 );
                            _stateChange( cpu, EV_CH_HYP );
                        }

                        more = ( c & 0x80 ) != 0;
                    }
                    else
                    {
                        /* Exception information byte 2, always the last; 0 1 SBZ SBZ Resume[3:0] */
                        cpu->resume = ( c & 0xf );
                        more = false;
                    }

                    j->byteCount++;

                    if ( !more )
                    {
                        _exception( j, cpu, ( j->exceptionByte0 & ( 1 << 5 ) ) != 0 );
                        newState = TRACE_IDLE;
                        retVal = TRACE_EV_MSG_RXED;
                    }

                    break;
                }


            // -----------------------------------------------------
            // VMID RELATED ACTIVITIES
            // -----------------------------------------------------
            case TRACE_GET_VMID: /* Collecting virtual machine ID */
                if ( cpu->vmid != c )
                {
                    cpu->vmid = c;
                    _stateChange( cpu, EV_CH_VMID );
                }

                DEBUG( "VMID Set to (%" PRIu32 ")" EOL, cpu->vmid );
                newState = TRACE_IDLE;
                retVal = TRACE_EV_MSG_RXED;
                break;

            // -----------------------------------------------------
            // TIMESTAMP RELATED ACTIVITIES
            // -----------------------------------------------------

            case TRACE_GET_TSTAMP: /* Collecting current timestamp (Figures 7-40 and 7-41) */
                {
                    /* Seven bits a byte, except that the ninth byte of a 64 bit timestamp has the last eight */
                    uint32_t width = ( j->byteCount < 8 ) ? 7 : 8;
                    uint32_t at = 7 * j->byteCount;

                    j->tsValue |= ( ( uint64_t )( c & ( ( 1 << width ) - 1 ) ) ) << at;
                    j->byteCount++;

                    if ( ( j->byteCount == 9 ) || ( !( c & 0x80 ) ) )
                    {
                        /* Bits that were not sent are as they were the last time that they were */
                        uint32_t bits = at + width;
                        uint64_t mask = ( bits >= 64 ) ? UINT64_MAX : ( ( UINT64_C( 1 ) << bits ) - 1 );

                        j->tsConstruct = ( j->tsConstruct & ~mask ) | ( j->tsValue & mask );
                        newState = TRACE_IDLE;
                        cpu->ts = j->tsGray ? _fromGray( j->tsConstruct ) : j->tsConstruct;
                        _stateChange( cpu, EV_CH_TSTAMP );

                        DEBUG( "CPU Timestamp %" PRIu64 EOL, cpu->ts );
                        retVal = TRACE_EV_MSG_RXED;
                    }

                    break;
                }

            // -----------------------------------------------------
            // CYCLECOUNT RELATED ACTIVITIES
            // -----------------------------------------------------

            case TRACE_GET_ICYCLECOUNT: /* Collecting cycle count on front of I-sync packet */
            case TRACE_GET_CYCLECOUNT:  /* Collecting cycle count as standalone packet (Figure 7-1) */
                if ( j->byteCount < 4 )
                {
                    j->cycleConstruct |= ( ( uint32_t )( c & 0x7f ) ) << ( j->byteCount * 7 );
                }
                else
                {
                    /* What is left of 32 bits. The rest of the byte is reserved. */
                    j->cycleConstruct |= ( ( uint32_t )( c & 0x0f ) ) << 28;
                }

                j->byteCount++;

                if ( ( !( c & ( 1 << 7 ) ) ) || ( j->byteCount == 5 ) )
                {
                    if ( j->p == TRACE_GET_ICYCLECOUNT )
                    {
                        /* Now go to get the rest of the I-sync packet. Collect either the context or the information byte next */
                        j->byteCount = 0;
                        newState = j->contextBytes ? TRACE_GET_CONTEXTBYTE : TRACE_GET_INFOBYTE;
                    }
                    else
                    {
                        newState = TRACE_IDLE;
                        /* A count of zero is the counter having overflowed, the length of the gap is not known */
                        cpu->cycleCount = j->cycleConstruct ? j->cycleConstruct : COUNT_UNKNOWN;
                        _stateChange( cpu, EV_CH_CYCLECOUNT );

                        DEBUG( "Cyclecount %" PRIu64 EOL, cpu->cycleCount );
                        retVal = TRACE_EV_MSG_RXED;
                    }
                }

                break;


            // -----------------------------------------------------
            // CONTEXTID RELATED ACTIVITIES
            // -----------------------------------------------------

            case TRACE_GET_CONTEXTID: /* Collecting contextID */
                j->contextConstruct |= ( ( uint32_t )c ) << ( 8 * j->byteCount );
                j->byteCount++;

                if ( j->byteCount == j->contextBytes )
                {
                    if ( cpu->contextID != j->contextConstruct )
                    {
                        cpu->contextID = j->contextConstruct;
                        _stateChange( cpu, EV_CH_CONTEXTID );
                    }

                    DEBUG( "CPU ContextID %" PRIu32 EOL, cpu->contextID );
                    retVal = TRACE_EV_MSG_RXED;
                    newState = TRACE_IDLE;
                }

                break;


            // -----------------------------------------------------
            // I-SYNC RELATED ACTIVITIES
            // -----------------------------------------------------

            case TRACE_GET_CONTEXTBYTE: /* Collecting I-sync context ID bytes */
                j->contextConstruct |= ( ( uint32_t )c ) << ( 8 * j->byteCount );
                j->byteCount++;

                if ( j->byteCount == j->contextBytes )
                {
                    if ( cpu->contextID != j->contextConstruct )
                    {
                        cpu->contextID = j->contextConstruct;
                        _stateChange( cpu, EV_CH_CONTEXTID );
                    }

                    newState = TRACE_GET_INFOBYTE;
                }

                break;

            // -----------------------------------------------------

            case TRACE_GET_INFOBYTE: /* Collecting I-sync information byte; LSiP Reason[1:0] J NS AltISA Hyp 1 (Figure 7-42) */
                j->iSyncIsLSiP = ( c & 0b10000000 ) != 0;
                j->iSyncReason = ( enum Reason )( ( c & 0b01100000 ) >> 5 );

                if ( j->iSyncIsLSiP != cpu->isLSiP )
                {
                    cpu->isLSiP = j->iSyncIsLSiP;
                    _stateChange( cpu, EV_CH_ISLSIP );
                }

                /* Jazelle state (bit 4) is dealt with along with the address, which is where the rest of the state is */
                j->raw[0] = c;

                if ( cpu->nonSecure != ( ( c & 0b00001000 ) != 0 ) )
                {
                    cpu->nonSecure = ( c & 0b00001000 ) != 0;
                    _stateChange( cpu, EV_CH_SECURE );
                }

                if ( ( !j->dataOnlyMode ) && ( cpu->altISA != ( ( c & 0b00000100 ) != 0 ) ) )
                {
                    cpu->altISA    = ( c & 0b00000100 ) != 0;
                    _stateChange( cpu, EV_CH_ALTISA );
                }

                if ( cpu->hyp != ( ( c & 0b00000010 ) != 0 ) )
                {
                    cpu->hyp       = ( c & 0b00000010 ) != 0;
                    _stateChange( cpu, EV_CH_HYP );
                }

                j->byteCount = 0;

                if ( j->dataOnlyMode )
                {
                    /* There is no address in this one (Figure 7-46) */
                    DEBUG( "ISYNC in dataOnlyMode" EOL );
                    _iSyncDone( j, cpu );
                    retVal = TRACE_EV_MSG_RXED;
                    newState = TRACE_IDLE;
                }
                else
                {
                    j->addrConstruct = 0;
                    newState = TRACE_GET_IADDRESS;
                }

                break;

            // -----------------------------------------------------

            case TRACE_GET_IADDRESS: /* Collecting I-sync address bytes; always four, with bit 0 for Thumb state */
                j->addrConstruct |= ( ( uint32_t )c ) << ( 8 * j->byteCount );
                j->byteCount++;

                if ( j->byteCount == 4 )
                {
                    _stateChange( cpu, EV_CH_ADDRESS );

                    if ( j->raw[0] & 0b00010000 )
                    {
                        /* This is Jazelle mode..can ignore the AltISA bit */
                        /* and bit 0 is bit 0 of the address (Table 7-20)  */
                        _setMode( cpu, TRACE_ADDRMODE_JAZELLE );
                    }
                    else if ( j->addrConstruct & ( 1 << 0 ) )
                    {
                        _setMode( cpu, TRACE_ADDRMODE_THUMB );
                        j->addrConstruct &= ~( 1 << 0 );
                    }
                    else
                    {
                        _setMode( cpu, TRACE_ADDRMODE_ARM );
                        j->addrConstruct &= 0xFFFFFFFC;
                    }

                    cpu->addr = j->addrConstruct;
                    _iSyncDone( j, cpu );
                    retVal = TRACE_EV_MSG_RXED;

                    if ( j->iSyncIsLSiP )
                    {
                        /* That was the address of a data instruction which is still going, and whose execution is implied as   */
                        /* if there were an E atom for it. The address of what is executing now follows, in the form of a branch */
                        /* address relative to this one.                                                                        */
                        cpu->eatoms = 1;
                        cpu->natoms = 0;
                        cpu->watoms = 0;
                        cpu->disposition = 1;
                        cpu->instCount++;
                        _stateChange( cpu, EV_CH_ENATOMS );
                        j->byteCount = 0;
                        newState = TRACE_GET_LSIP_ADDRESS;
                        DEBUG( "LSiP ISYNC with data instruction at 0x%08" PRIx64 EOL, cpu->addr );
                    }
                    else
                    {
                        DEBUG( "ISYNC with IADDRESS 0x%08" PRIx64 EOL, cpu->addr );
                        newState = TRACE_IDLE;
                    }
                }

                break;

            // -----------------------------------------------------
            // DATA TRACE, WHICH IS STEPPED OVER
            // -----------------------------------------------------

            case TRACE_SKIP_DATA_ADDRESS: /* One to five bytes, bit 7 set in all but the last */
                j->byteCount++;

                if ( ( !( c & 0x80 ) ) || ( j->byteCount == MAX_ADDRESS_BYTES ) )
                {
                    newState = j->dataValueBytes ? TRACE_SKIP_DATA_VALUE : TRACE_IDLE;
                }

                break;

            // -----------------------------------------------------

            case TRACE_SKIP_DATA_VALUE:
                if ( !--j->dataValueBytes )
                {
                    newState = TRACE_IDLE;
                }

                break;

                // -----------------------------------------------------

        }
    }

    if ( j->p != TRACE_UNSYNCED )
    {
        DEBUG( "%02x:%s --> %s %s(%d)", c, ( j->p == TRACE_IDLE ) ? _protoStateName[j->p] : "", _protoStateName[newState],
               ( ( newState == TRACE_IDLE ) ? ( ( retVal == TRACE_EV_NONE ) ? "!!!" : "OK" ) : " : " ), retVal );
    }

    j->p = newState;

    /* Tell the caller we have information to report if something interesting has happened. Having lost */
    /* synchronisation is only interesting if there was any to lose.                                    */
    if ( retVal == TRACE_EV_UNSYNCED )
    {
        return wasSynced;
    }

    return ( ( retVal != TRACE_EV_NONE ) && ( j->rxedISYNC ) );
}

// ====================================================================================================

static void _pumpDestroy( struct TRACEDecoderEngine *e )

{
    assert( e );
    free( e );
}

// ====================================================================================================

static bool _synced( struct TRACEDecoderEngine *e )

{
    assert( e );
    return ( ( struct ETM35DecodeState * )e )->p != TRACE_UNSYNCED;
}

// ====================================================================================================

static void _usingAltAddrEncode( struct TRACEDecoderEngine *e, bool using )

{
    ( ( struct ETM35DecodeState * )e )->usingAltAddrEncode = using;
}

// ====================================================================================================

static void _forceSync(  struct TRACEDecoderEngine *e, bool isSynced )

{
    if ( !isSynced )
    {
        ( ( struct ETM35DecodeState * )e )->asyncCount = 0;
        ( ( struct ETM35DecodeState * )e )->rxedISYNC = false;
    }

    ( ( struct ETM35DecodeState * )e )->p = ( isSynced ) ? TRACE_IDLE : TRACE_UNSYNCED;
}

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Publicly accessible methods
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================

void ETM35DecoderConfigure( struct TRACEDecoderEngine *e, bool mProfile, bool cycleAccurate, uint8_t contextBytes,
                            bool dataAddress, bool dataValue, bool dataOnly, bool timestampGray )

/* Say what the trace source is and how it has been set up, for the things that the trace does not itself say. */
/* These are; ARMv7-M or not, ETMCR bit 12, ETMCR bits 15:14 as a number of bytes (0, 1, 2 or 4), ETMCR bit 3,  */
/* ETMCR bit 2, ETMCR bit 20, and ETMCCER bit 28.                                                              */

{
    struct ETM35DecodeState *j = ( struct ETM35DecodeState * )e;

    assert( e );
    assert( contextBytes <= 4 );
    j->mProfile = mProfile;
    j->cycleAccurate = cycleAccurate;
    j->contextBytes = contextBytes;
    j->dataAddress = dataAddress;
    j->dataValue = dataValue;
    j->dataOnlyMode = dataOnly;
    j->tsGray = timestampGray;
}

// ====================================================================================================

struct TRACEDecoderEngine *ETM35DecoderPumpCreate( void )

{

    struct TRACEDecoderEngine *e = ( struct TRACEDecoderEngine * )calloc( 1, sizeof( struct ETM35DecodeState ) );
    e->action        = _pumpAction;
    e->destroy       = _pumpDestroy;
    e->synced        = _synced;
    e->forceSync     = _forceSync;
    e->altAddrEncode = _usingAltAddrEncode;

    /* What is most often on the other end of this is a Cortex-M with nothing optional turned on */
    ( ( struct ETM35DecodeState * )e )->mProfile = true;
    return e;
}

// ====================================================================================================
