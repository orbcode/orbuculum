/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * ETMv4 instruction trace decoder.
 *
 * The packet layouts implemented here are from ARM IHI0064H.b, ETMv4.0
 * through ETMv4.6.  In particular, address and timestamp fields are not
 * byte-aligned: their payload bits and continuation bits have different
 * meanings and must be assembled explicitly.
 */

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "msgDecoder.h"
#include "traceDecoder.h"
#include "generics.h"

enum TRACE_ETM4protoState
{
    TRACE_UNSYNCED,
    TRACE_ASYNC,
    TRACE_IDLE,
    TRACE_WAIT_INFO,
    TRACE_GET_INFO_PLCTL,
    TRACE_GET_INFO_INFO,
    TRACE_GET_INFO_KEY,
    TRACE_GET_INFO_SPEC,
    TRACE_GET_INFO_CYCT,
    TRACE_EXTENSION,
    TRACE_GET_TIMESTAMP,
    TRACE_GET_TS_CC,
    TRACE_COMMIT,
    TRACE_CANCEL,
    TRACE_GET_CYCLECOUNT,
    TRACE_GET_CC_COMMIT,
    TRACE_GET_CC_COUNT,
    TRACE_GET_SHORT_ADDR,
    TRACE_GET_32BIT_ADDR,
    TRACE_GET_64BIT_ADDR,
    TRACE_GET_Q_SHORT_ADDR,
    TRACE_GET_Q_LONG_ADDR,
    TRACE_GET_Q_COUNT,
    TRACE_GET_CONTEXT,
    TRACE_GET_VCONTEXT,
    TRACE_GET_CONTEXT_ID,
    TRACE_GET_EXCEPTIONINFO1,
    TRACE_GET_EXCEPTIONINFO2,
    TRACE_GET_EXCEPTION_ADDR,
    TRACE_GET_COND_KEY,
    TRACE_GET_COND_RESULT1,
    TRACE_GET_COND_RESULT3,
    TRACE_GET_COND_SINGLE
};

#define COND_LOAD_TRACED  1
#define COND_STORE_TRACED 2
#define COND_ALL_TRACED   7
/* Word-aligned ARM, halfword-aligned Thumb (Table 6-19). */
enum InstSet { IS0, IS1 };

struct ETM4Address
{
    uint64_t addr;
    enum InstSet inst;
};

struct ETM4DecodeState
{
    struct TRACEDecoderEngine e; /* Must be first for object method access. */
    enum TRACE_ETM4protoState p;

    uint8_t asyncCount;
    bool extensionPending;
    bool rxedISYNC;
    bool waitInfo;
    bool resync;
    bool resyncAtomSeen;

    uint8_t plctl;
    bool cc_enabled;
    uint8_t cond_enabled;
    bool load_traced;
    bool store_traced;
    bool haveContext;

    uint32_t context;
    uint32_t vcontext;
    uint8_t contextInfo;
    bool contextHasID;
    bool contextHasVMID;

    uint32_t nextrhkey;
    uint32_t spec;
    uint32_t cyct;
    uint32_t condCKey;
    uint32_t condRKey;

    uint8_t ex0;
    uint8_t exceptionEE;
    uint16_t exceptionType;
    bool exceptionSerious;
    bool exceptionPending;
    bool exceptionAddress;
    bool addressEmit;
    bool contextEmit;

    bool cc_follows;
    bool ccUnknown;
    bool cycleCountUnknown;
    bool ccCommitPresent;
    uint8_t ccFormat;
    uint8_t idx;                 /* Payload byte index for the current section. */
    uint64_t value;              /* Generic variable-length field assembly. */
    uint64_t cntUpdate;

    uint8_t vmidBytes;           /* TRCIDR2.VMIDSIZE: 0, 1, 2 or 4. */
    uint8_t timestampBits;       /* TRCIDR0.TSSIZE: 48 or 64. */
    bool commitOption;           /* TRCIDR0.COMMOPT. */
    uint32_t maxSpecDepth;
    uint32_t p0KeyMax;           /* TRCIDR9.NUMP0KEY. */
    uint32_t condKeyMax;         /* cond_key_max_incr: normal C/R keys. */
    uint32_t condSpecialKeys;    /* TRCIDR13.NUMCONDSPC. */
    bool condPassFail;           /* TRCIDR0.CONDTYPE: pass/fail rather than APSR. */
    bool mProfile;               /* Exception Return is a P0 element (ARMv6-M, ARMv7-M, ARMv8-M). */

    uint8_t qType;
    bool qAddress;
    uint8_t qImpliedExact;
    bool qHasAddress;

    uint8_t condSets;
    uint8_t condCI;
    uint8_t condNextCI;
    uint32_t condKey;
    uint32_t condResult;

    struct ETM4Address q[3];      /* address_regs[0..2] */
};

#define DEBUG(...) { if ( cpu->report ) cpu->report( V_DEBUG, __VA_ARGS__ ); }

static void _stateChange( struct TRACECPUState *cpu, enum TRACEchanges c )
{
    assert( c < EV_CH_NUM_CHANGES );
    cpu->changeRecord |= UINT64_C( 1 ) << c;
}

static void _flushQ( struct ETM4DecodeState *j )
{
    memset( j->q, 0, sizeof( j->q ) );
}

static void _pushQ( struct ETM4DecodeState *j, uint64_t addr, enum InstSet inst )
{
    j->q[2] = j->q[1];
    j->q[1] = j->q[0];
    j->q[0].addr = addr;
    j->q[0].inst = inst;
}

static enum TRACE_ETM4protoState _returnIdle( const struct ETM4DecodeState *j )
{
    return j->waitInfo ? TRACE_WAIT_INFO : TRACE_IDLE;
}

static uint64_t _fieldMask( unsigned width, unsigned offset )
{
    assert( width > 0 && width <= 64 && offset < 64 && width + offset <= 64 );

    if ( width == 64 )
    {
        return UINT64_MAX;
    }

    return ( ( UINT64_C( 1 ) << width ) - 1 ) << offset;
}

static void _replaceField( uint64_t *value, unsigned width, unsigned offset, uint64_t data )
{
    uint64_t mask = _fieldMask( width, offset );
    *value = ( *value & ~mask ) | ( ( data << offset ) & mask );
}

static void _reportInfo( struct TRACECPUState *cpu, const struct ETM4DecodeState *j )
{
    DEBUG( EOL "Cycle counting is %senabled" EOL,
           j->cc_enabled ? "" : "not " );
    DEBUG( "Conditional loads are %straced" EOL,
           ( j->cond_enabled & COND_LOAD_TRACED ) ? "" : "not " );
    DEBUG( "Conditional stores are %straced" EOL,
           ( j->cond_enabled & COND_STORE_TRACED ) ? "" : "not " );
    DEBUG( "All conditionals are %straced" EOL,
           ( j->cond_enabled == COND_ALL_TRACED ) ? "" : "not " );
    DEBUG( "Next RH key is %" PRIu32 EOL, j->nextrhkey );
    DEBUG( "Current speculative depth is %" PRIu32 EOL, j->spec );
    DEBUG( "CYCNT threshold value is %" PRIu32 EOL, j->cyct );
}

static void _syncP0State( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    cpu->p0Key = j->nextrhkey;
    cpu->specDepth = j->spec;
}

static void _commitElement( struct TRACECPUState *cpu, uint32_t count )
{
    if ( count != 0 )
    {
        cpu->commitCount += count;
        _stateChange( cpu, EV_CH_COMMIT );
    }
}

static void _p0Element( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    j->nextrhkey = ( j->nextrhkey + 1 ) % j->p0KeyMax;
    j->spec++;

    if ( j->spec > j->maxSpecDepth )
    {
        _commitElement( cpu, 1 );
        j->spec--;
    }

    _syncP0State( j, cpu );
}

static bool _emitAtoms( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                        uint32_t count, uint32_t executed, uint64_t disposition )
{
    assert( executed <= count );
    cpu->eatoms = executed;
    cpu->natoms = count - executed;
    cpu->disposition = disposition;
    cpu->instCount += count;

    for ( uint32_t n = 0; n < count; n++ )
    {
        _p0Element( j, cpu );
    }

    if ( j->resync )
    {
        j->resyncAtomSeen = true;
    }

    _stateChange( cpu, EV_CH_ENATOMS );
    return true;
}

/* A Q element implies executed instructions, but does not describe their
 * individual branch dispositions.  Keep it distinct from Atom elements. */
static bool _handleQ( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                      uint64_t count, bool unknown )
{
    cpu->qCount = unknown ? 0 : count;
    cpu->qUnknown = unknown;

    if ( !unknown )
    {
        cpu->instCount += count;
    }

    _stateChange( cpu, EV_CH_Q );
    _p0Element( j, cpu );
    return true;
}

static uint32_t _condNextKey( const struct ETM4DecodeState *j, uint32_t key )
{
    return ( key + 1 ) % j->condKeyMax;
}

static bool _condKeyValid( const struct ETM4DecodeState *j, uint64_t key )
{
    return key < ( uint64_t )j->condKeyMax + j->condSpecialKeys;
}

static void _beginConditional( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    cpu->condCCount = 0;
    cpu->condRCount = 0;
    cpu->condResult = 0;
    cpu->condFlush = false;
    cpu->condCKey = j->condCKey;
    cpu->condRKey = j->condRKey;
}

static void _conditionalC( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    j->condCKey = _condNextKey( j, j->condCKey );
    cpu->condCCount++;
    cpu->condCKey = j->condCKey;
}

static bool _conditionalTokenResult( const struct ETM4DecodeState *j,
                                     uint32_t token, unsigned width,
                                     uint32_t *result )
{
    if ( j->condPassFail )
    {
        if ( width != 2 || token > 1 )
        {
            return false;
        }

        *result = token;
        return true;
    }

    if ( width == 2 )
    {
        static const uint32_t apsr[3] = { 0x2, 0x8, 0x6 };

        if ( token >= 3 )
        {
            return false;
        }

        *result = apsr[token];
        return true;
    }

    if ( width == 4 )
    {
        if ( ( token & 3 ) != 3 )
        {
            return false;
        }

        switch ( token )
        {
            case 0x3:
                *result = 0xa;
                return true; /* N and C set. */

            case 0x7:
                *result = 0x0;
                return true; /* No flags set. */

            case 0xb:
                *result = 0x4;
                return true; /* Z set. */

            default:
                return false;
        }
    }

    return false;
}

static void _conditionalResult( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                                uint32_t key, uint32_t result )
{
    /* Special keys advance the normal key space without becoming its value. */
    if ( key >= j->condKeyMax )
    {
        j->condRKey = _condNextKey( j, j->condRKey );
    }
    else
    {
        j->condRKey = key;
    }

    cpu->condRCount++;
    cpu->condResult = result;
    cpu->condCKey = j->condCKey;
    cpu->condRKey = key;
}

static void _resolveConditional( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    do
    {
        _conditionalC( j, cpu );
    }
    while ( j->condCKey != j->condRKey );
}

static bool _conditionalEvent( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    _stateChange( cpu, EV_CH_CONDITIONAL );
    j->p = _returnIdle( j );
    return true;
}

static void _cancelElements( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                             uint32_t count, bool mispredict )
{
    cpu->cancelCount += count;
    _stateChange( cpu, EV_CH_CANCELLED );
    j->spec = count > j->spec ? 0 : j->spec - count;
    j->nextrhkey = ( j->nextrhkey + j->p0KeyMax - ( count % j->p0KeyMax ) ) % j->p0KeyMax;
    _syncP0State( j, cpu );

    if ( mispredict )
    {
        cpu->mispredict = true;
        cpu->condFlush = true;
        _stateChange( cpu, EV_CH_MISPREDICT );
        _stateChange( cpu, EV_CH_CONDITIONAL );
    }
}

static void _mispredictElement( struct TRACECPUState *cpu )
{
    cpu->mispredict = true;
    cpu->condFlush = true;
    _stateChange( cpu, EV_CH_MISPREDICT );
    _stateChange( cpu, EV_CH_CONDITIONAL );
}

static void _branchFutureFlush( struct TRACECPUState *cpu )
{
    cpu->branchFutureFlush = true;
    _stateChange( cpu, EV_CH_BRANCH_FUTURE_FLUSH );
}

static void _beginPacket( struct TRACECPUState *cpu )
{
    cpu->commitCount = 0;
    cpu->cancelCount = 0;
    cpu->mispredict = false;
    cpu->branchFutureFlush = false;
    cpu->condFlush = false;
}

static void _setAddressMode( struct TRACECPUState *cpu, enum InstSet inst )
{
    cpu->addrMode = ( inst == IS1 ) ? TRACE_ADDRMODE_THUMB : TRACE_ADDRMODE_ARM;
    cpu->thumb = ( inst == IS1 );
}

/* Complete an address after its payload and, when present, context are done. */
static bool _completeAddress( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    cpu->addr = j->q[0].addr;
    _setAddressMode( cpu, j->q[0].inst );

    if ( j->resync && j->resyncAtomSeen )
    {
        /* The implicit-branch Atom precedes the Address element. */
        j->resync = false;
        j->resyncAtomSeen = false;
        j->rxedISYNC = true;
    }

    if ( j->exceptionPending )
    {
        cpu->exception = j->exceptionType;
        cpu->serious = j->exceptionSerious;

        if ( j->addressEmit )
        {
            _stateChange( cpu, EV_CH_ADDRESS );
        }

        _stateChange( cpu, EV_CH_EX_ENTRY );

        /* An Exception element is a P0 element, like any other (IHI0064H.a 5.2.6) */
        _p0Element( j, cpu );
        j->exceptionPending = false;
        return true;
    }

    _stateChange( cpu, EV_CH_ADDRESS );
    return true;
}

static bool _exactMatch( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                         unsigned match )
{
    struct ETM4Address entry;

    if ( match >= 3 )
    {
        DEBUG( "Reserved Exact Match header 0x93" EOL );
        return false;
    }

    entry = j->q[match];
    _pushQ( j, entry.addr, entry.inst );
    return _completeAddress( j, cpu );
}

static void _beginAddress( struct ETM4DecodeState *j, enum InstSet inst,
                           bool zeroAddress, bool withContext, bool qPacket,
                           uint8_t qType, bool qLong )
{
    uint64_t base = j->q[0].addr;

    _pushQ( j, zeroAddress ? 0 : base, inst );

    if ( zeroAddress )
    {
        /* A 64-bit Long Address replaces the complete address. */
        j->q[0].addr = 0;
    }
    else
    {
        /* A 32-bit Long Address replaces only the low word. */
        j->q[0].addr &= ~UINT64_C( 0xffffffff );
    }

    j->q[0].addr &= ~( inst == IS0 ? UINT64_C( 3 ) : UINT64_C( 1 ) );
    j->haveContext = withContext;
    j->idx = 0;
    j->qAddress = qPacket;
    j->qType = qType;
    j->qHasAddress = qPacket;
    j->qImpliedExact = 0xff;
    j->addressEmit = !j->exceptionPending || ( j->exceptionEE == 2 );
    j->contextEmit = j->addressEmit;

    if ( qPacket )
    {
        j->p = qLong ? TRACE_GET_Q_LONG_ADDR : TRACE_GET_Q_SHORT_ADDR;
    }
    else if ( zeroAddress )
    {
        j->p = TRACE_GET_64BIT_ADDR;
    }
    else
    {
        j->p = TRACE_GET_32BIT_ADDR;
    }
}

static void _beginShortAddress( struct ETM4DecodeState *j, enum InstSet inst,
                                bool qPacket, uint8_t qType )
{
    uint64_t base = j->q[0].addr;
    uint64_t mask = ( inst == IS0 ) ? UINT64_C( 0x1ff ) : UINT64_C( 0xff );

    _pushQ( j, base & ~mask, inst );
    j->haveContext = false;
    j->idx = 0;
    j->qAddress = qPacket;
    j->qType = qType;
    j->qHasAddress = qPacket;
    j->qImpliedExact = 0xff;
    j->addressEmit = !j->exceptionPending || ( j->exceptionEE == 2 );
    j->contextEmit = j->addressEmit;
    j->p = qPacket ? TRACE_GET_Q_SHORT_ADDR : TRACE_GET_SHORT_ADDR;
}

static void _startTraceInfo( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    _flushQ( j );
    j->plctl = 0;
    j->value = 0;
    j->idx = 0;
    j->nextrhkey = 0;
    j->spec = 0;
    j->cyct = 0;
    j->condCKey = 0;
    j->condRKey = 0;
    j->cc_enabled = false;
    j->cond_enabled = 0;
    j->load_traced = false;
    j->store_traced = false;
    j->haveContext = false;
    j->exceptionPending = false;
    j->exceptionAddress = false;
    j->resync = false;
    j->qAddress = false;
    j->qHasAddress = false;

    /* TraceInfoPacket() reset requirements from IHI0064H.b. */
    cpu->addr = ADDRESS_UNKNOWN;
    cpu->ts = 0;
    cpu->contextID = 0;
    cpu->vmid = 0;
    cpu->exceptionLevel = 0;
    cpu->amSecure = true;
    cpu->nonSecure = false;
    cpu->am64bit = false;

    /* Trace Info resets the address queue, but not the cumulative cycle count. */
    j->p = TRACE_GET_INFO_PLCTL;
}

static enum TRACE_ETM4protoState _nextInfoState( const struct ETM4DecodeState *j,
        enum TRACE_ETM4protoState current )
{
    switch ( current )
    {
        case TRACE_GET_INFO_PLCTL:
                    if ( j->plctl & 0x01 )
                {
                    return TRACE_GET_INFO_INFO;
                }

            if ( j->plctl & 0x02 )
            {
                return TRACE_GET_INFO_KEY;
            }

            if ( j->plctl & 0x04 )
            {
                return TRACE_GET_INFO_SPEC;
            }

            if ( j->plctl & 0x08 )
            {
                return TRACE_GET_INFO_CYCT;
            }

            return _returnIdle( j );

        case TRACE_GET_INFO_INFO:
            if ( j->plctl & 0x02 )
            {
                return TRACE_GET_INFO_KEY;
            }

            if ( j->plctl & 0x04 )
            {
                return TRACE_GET_INFO_SPEC;
            }

            if ( j->plctl & 0x08 )
            {
                return TRACE_GET_INFO_CYCT;
            }

            return _returnIdle( j );

        case TRACE_GET_INFO_KEY:
            if ( j->plctl & 0x04 )
            {
                return TRACE_GET_INFO_SPEC;
            }

            if ( j->plctl & 0x08 )
            {
                return TRACE_GET_INFO_CYCT;
            }

            return _returnIdle( j );

        case TRACE_GET_INFO_SPEC:
            if ( j->plctl & 0x08 )
            {
                return TRACE_GET_INFO_CYCT;
            }

            return _returnIdle( j );

        default:
            return _returnIdle( j );
    }
}

static bool _infoByte( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                       uint8_t c )
{
    enum TRACE_ETM4protoState current = j->p;
    bool last = ( c & 0x80 ) == 0;
    bool hasNext;
    uint8_t data = c & 0x7f;

    if ( current == TRACE_GET_INFO_CYCT && j->idx == 1 )
    {
        /* CYCT is at most 12 bits; the second byte has five data bits. */
        data = c & 0x1f;
        last = true;
    }

    if ( j->idx >= 9 )
    {
        DEBUG( "Trace Info field is too long" EOL );
        j->rxedISYNC = false;
        j->waitInfo = false;
        j->p = TRACE_UNSYNCED;
        return false;
    }

    j->value |= ( uint64_t )data << ( j->idx * 7 );
    j->idx++;

    if ( !last && !( current == TRACE_GET_INFO_CYCT && j->idx >= 2 ) )
    {
        return false;
    }

    switch ( current )
    {
        case TRACE_GET_INFO_PLCTL:
            j->plctl = ( uint8_t )j->value & 0x0f;
            break;

        case TRACE_GET_INFO_INFO:
            j->cc_enabled = ( j->value & 0x01 ) != 0;
            j->cond_enabled = ( j->value >> 1 ) & 0x07;
            j->load_traced = ( j->value & 0x10 ) != 0;
            j->store_traced = ( j->value & 0x20 ) != 0;
            break;

        case TRACE_GET_INFO_KEY:
            j->nextrhkey = ( uint32_t )j->value;
            break;

        case TRACE_GET_INFO_SPEC:
            j->spec = ( uint32_t )j->value;
            break;

        case TRACE_GET_INFO_CYCT:
            j->cyct = j->cc_enabled ? ( uint32_t )j->value : 0;
            break;

        default:
            break;
    }

    switch ( current )
    {
        case TRACE_GET_INFO_PLCTL:
            hasNext = j->plctl != 0;
            break;

        case TRACE_GET_INFO_INFO:
            hasNext = ( j->plctl & 0x0e ) != 0;
            break;

        case TRACE_GET_INFO_KEY:
            hasNext = ( j->plctl & 0x0c ) != 0;
            break;

        case TRACE_GET_INFO_SPEC:
            hasNext = ( j->plctl & 0x08 ) != 0;
            break;

        default:
            hasNext = false;
            break;
    }

    if ( hasNext )
    {
        j->value = 0;
        j->idx = 0;
        j->p = _nextInfoState( j, current );
        return false;
    }

    _reportInfo( cpu, j );
    _syncP0State( j, cpu );
    _stateChange( cpu, EV_CH_TRACEINFO );
    cpu->condCKey = j->condCKey;
    cpu->condRKey = j->condRKey;

    if ( j->waitInfo )
    {
        j->waitInfo = false;
        j->rxedISYNC = true;
    }

    j->p = TRACE_IDLE;
    return true;
}

static void _startTimestamp( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                             uint8_t header )
{
    j->cc_follows = ( header & 1 ) != 0;
    j->idx = 0;
    j->value = 0;
    /* N=0 makes this Timestamp element's COUNT unknown; it does not
     * change the cumulative Cycle Count state. */
    cpu->timestampCount = 0;
    cpu->timestampCountUnknown = !j->cc_follows;
    j->p = TRACE_GET_TIMESTAMP;
}

static bool _timestampByte( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                            uint8_t c )
{
    unsigned maxBytes = ( j->timestampBits == 48 ) ? 7 : 9;
    bool complete = false;

    if ( j->idx >= maxBytes )
    {
        j->rxedISYNC = false;
        j->p = TRACE_UNSYNCED;
        return false;
    }

    if ( j->idx == maxBytes - 1 )
    {
        if ( j->timestampBits == 48 )
        {
            _replaceField( &cpu->ts, 6, 42, c & 0x3f );
        }
        else
        {
            _replaceField( &cpu->ts, 8, 56, c );
        }

        complete = true;
    }
    else
    {
        _replaceField( &cpu->ts, 7, j->idx * 7, c & 0x7f );
        complete = ( c & 0x80 ) == 0;
    }

    j->idx++;

    if ( !complete )
    {
        return false;
    }

    _stateChange( cpu, EV_CH_TSTAMP );

    if ( j->cc_follows )
    {
        j->idx = 0;
        j->value = 0;
        j->p = TRACE_GET_TS_CC;
        return false;             /* Report after COUNT has been consumed. */
    }

    j->p = _returnIdle( j );
    return true;
}

static bool _timestampCountByte( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                                 uint8_t c )
{
    uint8_t data = ( j->idx == 2 ) ? ( c & 0x3f ) : ( c & 0x7f );
    bool last = ( c & 0x80 ) == 0 || j->idx == 2;

    if ( j->idx >= 3 )
    {
        j->rxedISYNC = false;
        j->p = TRACE_UNSYNCED;
        return false;
    }

    j->value |= ( uint64_t )data << ( j->idx * 7 );
    j->idx++;

    if ( !last )
    {
        return false;
    }

    /* Timestamp COUNT is not an increment to the cumulative cycle count. */
    cpu->timestampCount = j->value;
    cpu->timestampCountUnknown = false;
    j->p = _returnIdle( j );
    return true;
}

static void _setCycleCount( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                            uint64_t value, bool known )
{
    if ( !known )
    {
        /* Once an explicit UNKNOWN is seen, no later increment can make the
         * cumulative total known again.  The initial UNKNOWN is different:
         * the first known Cycle Count element establishes the total. */
        if ( cpu->cycleCount != COUNT_UNKNOWN )
        {
            j->cycleCountUnknown = true;
        }

        cpu->cycleCount = COUNT_UNKNOWN;
    }
    else if ( j->cycleCountUnknown )
    {
        cpu->cycleCount = COUNT_UNKNOWN;
    }
    else if ( cpu->cycleCount == COUNT_UNKNOWN )
    {
        cpu->cycleCount = value;
    }
    else
    {
        cpu->cycleCount += value;
    }

    _stateChange( cpu, EV_CH_CYCLECOUNT );
}

static bool _variableByte( struct ETM4DecodeState *j, uint8_t c, unsigned maxBytes,
                           bool *last )
{
    if ( j->idx >= maxBytes || j->idx >= 9 )
    {
        return false;
    }

    j->value |= ( uint64_t )( c & 0x7f ) << ( j->idx * 7 );
    j->idx++;
    *last = ( c & 0x80 ) == 0;
    return true;
}

static bool _finishQ( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    bool emit = _handleQ( j, cpu, j->value, false );

    if ( j->qHasAddress )
    {
        if ( j->qImpliedExact != 0xff )
        {
            unsigned match = j->qImpliedExact;
            struct ETM4Address entry = j->q[match];
            _pushQ( j, entry.addr, entry.inst );
        }

        /* Q address elements have the same queue and synchronisation rules
         * as ordinary Address packets. */
        emit = _completeAddress( j, cpu ) || emit;
    }

    j->qAddress = false;
    j->qHasAddress = false;
    j->p = _returnIdle( j );
    return emit;
}

static bool _qByte( struct ETM4DecodeState *j, struct TRACECPUState *cpu, uint8_t c )
{
    uint8_t data = c & 0x7f;

    /* COUNT has no architectural byte limit.  Reject only values that cannot
     * be represented by the decoder's 64-bit count, rather than imposing the
     * nine-byte limit used by other variable-length fields. */
    if ( j->idx >= 10 || ( j->idx == 9 && data > 1 ) )
    {
        j->rxedISYNC = false;
        j->p = TRACE_UNSYNCED;
        return false;
    }

    j->value |= ( uint64_t )data << ( j->idx * 7 );
    j->idx++;

    if ( c & 0x80 )
    {
        return false;
    }

    if ( j->value == 0 )
    {
        DEBUG( "Q COUNT must be nonzero" EOL );
        j->rxedISYNC = false;
        j->p = TRACE_UNSYNCED;
        return false;
    }

    return _finishQ( j, cpu );
}

static bool _finishContext( struct ETM4DecodeState *j, struct TRACECPUState *cpu )
{
    if ( j->haveContext )
    {
        j->p = _returnIdle( j );
        return _completeAddress( j, cpu );
    }

    j->p = _returnIdle( j );
    return true;
}

static bool _contextInfo( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                          uint8_t c )
{
    j->contextInfo = c;
    j->contextHasID = ( c & 0x80 ) != 0;
    j->contextHasVMID = ( c & 0x40 ) != 0;
    j->context = 0;
    j->vcontext = 0;
    j->idx = 0;

    cpu->exceptionLevel = c & 3;
    cpu->am64bit = ( c & 0x10 ) != 0;
    bool nonSecure = ( c & 0x20 ) != 0;
    bool secureChanged = nonSecure != cpu->nonSecure;
    cpu->nonSecure = nonSecure;
    cpu->amSecure = !cpu->nonSecure;

    if ( j->contextEmit && secureChanged )
    {
        /* Context is repeated at every sync point; only report real changes.
         * ETMv4 has no AltISA indication, so that flag is never raised here. */
        _stateChange( cpu, EV_CH_SECURE );
    }

    if ( j->contextHasVMID )
    {
        if ( j->vmidBytes == 0 )
        {
            DEBUG( "VMID section with no configured VMID size" EOL );
            j->rxedISYNC = false;
            j->p = TRACE_UNSYNCED;
            return false;
        }

        j->p = TRACE_GET_VCONTEXT;
    }
    else if ( j->contextHasID )
    {
        j->p = TRACE_GET_CONTEXT_ID;
    }
    else
    {
        return _finishContext( j, cpu );
    }

    return false;
}

static bool _contextByte( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                          uint8_t c, bool virtualContext )
{
    if ( j->idx >= 4 )
    {
        j->rxedISYNC = false;
        j->p = TRACE_UNSYNCED;
        return false;
    }

    if ( virtualContext )
    {
        j->vcontext |= ( uint32_t )c << ( j->idx * 8 );
        j->idx++;

        if ( j->idx < j->vmidBytes )
        {
            return false;
        }

        cpu->vmid = j->vcontext;

        if ( j->contextEmit )
        {
            _stateChange( cpu, EV_CH_VMID );
        }

        j->idx = 0;

        if ( j->contextHasID )
        {
            j->p = TRACE_GET_CONTEXT_ID;
            return false;
        }
    }
    else
    {
        /* CIDSIZE has one supported nonzero value: four bytes. */
        j->context |= ( uint32_t )c << ( j->idx * 8 );
        j->idx++;

        if ( j->idx < 4 )
        {
            return false;
        }

        cpu->contextID = j->context;

        if ( j->contextEmit )
        {
            _stateChange( cpu, EV_CH_CONTEXTID );
        }
    }

    return _finishContext( j, cpu );
}

static bool _addressByte( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                          uint8_t c )
{
    enum InstSet inst = j->q[0].inst;
    bool complete = false;

    switch ( j->p )
    {
        case TRACE_GET_SHORT_ADDR:
        case TRACE_GET_Q_SHORT_ADDR:
            if ( j->idx == 0 )
            {
                _replaceField( &j->q[0].addr, 7, inst == IS0 ? 2 : 1, c & 0x7f );
                j->idx = 1;
                complete = ( c & 0x80 ) == 0;
            }
            else if ( j->idx == 1 )
            {
                /* The second short-address byte is a full eight-bit field. */
                _replaceField( &j->q[0].addr, 8, inst == IS0 ? 9 : 8, c );
                j->idx = 2;
                complete = true;
            }
            else
            {
                j->rxedISYNC = false;
                j->p = TRACE_UNSYNCED;
                return false;
            }

            break;

        case TRACE_GET_32BIT_ADDR:
        case TRACE_GET_Q_LONG_ADDR:
            if ( j->idx == 0 )
            {
                _replaceField( &j->q[0].addr, 7, inst == IS0 ? 2 : 1, c & 0x7f );
            }
            else if ( j->idx == 1 )
            {
                if ( inst == IS0 )
                {
                    _replaceField( &j->q[0].addr, 7, 9, c & 0x7f );
                }
                else
                {
                    _replaceField( &j->q[0].addr, 8, 8, c );
                }
            }
            else if ( j->idx == 2 )
            {
                _replaceField( &j->q[0].addr, 8, 16, c );
            }
            else if ( j->idx == 3 )
            {
                _replaceField( &j->q[0].addr, 8, 24, c );
                complete = true;
            }
            else
            {
                j->rxedISYNC = false;
                j->p = TRACE_UNSYNCED;
                return false;
            }

            j->idx++;
            break;

        case TRACE_GET_64BIT_ADDR:
            if ( j->idx == 0 )
            {
                _replaceField( &j->q[0].addr, 7, inst == IS0 ? 2 : 1, c & 0x7f );
            }
            else if ( j->idx == 1 )
            {
                if ( inst == IS0 )
                {
                    _replaceField( &j->q[0].addr, 7, 9, c & 0x7f );
                }
                else
                {
                    _replaceField( &j->q[0].addr, 8, 8, c );
                }
            }
            else if ( j->idx >= 2 && j->idx < 8 )
            {
                _replaceField( &j->q[0].addr, 8, 16 + ( j->idx - 2 ) * 8, c );
            }

            if ( j->idx == 7 )
            {
                complete = true;
            }

            j->idx++;
            break;

        default:
            j->rxedISYNC = false;
            j->p = TRACE_UNSYNCED;
            return false;
    }

    if ( !complete )
    {
        return false;
    }

    if ( j->qAddress )
    {
        j->idx = 0;
        j->value = 0;
        j->p = TRACE_GET_Q_COUNT;
        return false;
    }

    if ( j->haveContext )
    {
        j->p = TRACE_GET_CONTEXT;
        return false;
    }

    j->p = _returnIdle( j );
    return _completeAddress( j, cpu );
}

static bool _extensionPacket( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                              uint8_t c )
{
    bool emit = false;

    switch ( c )
    {
        case 0x03:                 /* Discard */
            _beginConditional( j, cpu );
            cpu->condFlush = true;
            _stateChange( cpu, EV_CH_DISCARD );
            _stateChange( cpu, EV_CH_TRACESTOP );
            _stateChange( cpu, EV_CH_CONDITIONAL );
            j->spec = 0;
            emit = true;
            break;

        case 0x05:                 /* Overflow */
            _beginConditional( j, cpu );
            cpu->condFlush = true;
            cpu->overflows++;
            _stateChange( cpu, EV_CH_OVERFLOW );
            _stateChange( cpu, EV_CH_DISCARD );
            _stateChange( cpu, EV_CH_CONDITIONAL );
            j->spec = 0;
            emit = true;
            break;

        case 0x07:                 /* Branch Future Flush */
            break;

        default:
            DEBUG( "Reserved extension packet 0x%02x" EOL, c );
            break;
    }

    j->p = _returnIdle( j );
    return emit;
}

static bool _cancelAtoms( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                          uint8_t header )
{
    ( void )j;
    uint8_t a = header & 3;

    switch ( a )
    {
        case 1:
            return _emitAtoms( j, cpu, 1, 1, 1 );

        case 2:
            return _emitAtoms( j, cpu, 2, 2, 3 );

        case 3:
            return _emitAtoms( j, cpu, 1, 0, 0 );

        default:
            return false;
    }
}

static bool _startQ( struct ETM4DecodeState *j, struct TRACECPUState *cpu,
                     uint8_t header )
{
    uint8_t type = header & 0x0f;
    j->qType = type;
    j->qImpliedExact = 0xff;
    j->qHasAddress = false;
    j->qAddress = false;
    j->idx = 0;
    j->value = 0;

    switch ( type )
    {
        case 0:
        case 1:
        case 2:
            j->qImpliedExact = type;
            j->qHasAddress = true;
            j->p = TRACE_GET_Q_COUNT;
            return false;

        case 5:
        case 6:
            _beginShortAddress( j, type == 5 ? IS0 : IS1, true, type );
            return false;

        case 10:
        case 11:
            _beginAddress( j, type == 10 ? IS0 : IS1, false, false, true, type, true );
            return false;

        case 12:
            j->p = TRACE_GET_Q_COUNT;
            return false;

        case 15:
            j->p = _returnIdle( j );
            return _handleQ( j, cpu, 0, true );

        default:
            DEBUG( "Reserved Q packet type 0x%x" EOL, type );
            j->rxedISYNC = false;
            j->p = TRACE_UNSYNCED;
            return false;
    }
}

static bool _pumpAction( struct TRACEDecoderEngine *e, struct TRACECPUState *cpu,
                         uint8_t c )
{
    struct ETM4DecodeState *j = ( struct ETM4DecodeState * )e;
    bool replay = true;
    bool emit = false;

    assert( j );

    while ( replay )
    {
        replay = false;
        emit = false;

        if ( j->p == TRACE_IDLE )
        {
            _beginPacket( cpu );
        }

        switch ( j->p )
        {
            case TRACE_UNSYNCED:
                if ( c == 0 )
                {
                    if ( j->asyncCount < 11 )
                    {
                        j->asyncCount++;
                    }
                }
                else if ( c == 0x80 && j->asyncCount == 11 )
                {
                    j->asyncCount = 0;
                    j->rxedISYNC = false;
                    j->waitInfo = true;
                    j->resync = false;
                    j->p = TRACE_WAIT_INFO;
                    DEBUG( "A-Sync Accumulation complete" EOL );
                }
                else
                {
                    j->asyncCount = 0;
                }

                break;

            case TRACE_ASYNC:
                if ( c == 0 )
                {
                    if ( j->asyncCount < 11 )
                    {
                        j->asyncCount++;
                    }
                }
                else if ( c == 0x80 && j->asyncCount == 11 )
                {
                    j->asyncCount = 0;
                    j->extensionPending = false;
                    j->rxedISYNC = false;
                    j->waitInfo = true;
                    j->resync = false;
                    j->p = TRACE_WAIT_INFO;
                    DEBUG( "A-Sync Accumulation complete" EOL );
                }
                else if ( j->extensionPending && j->asyncCount == 1 )
                {
                    /* 0x00 followed by one byte is an extension packet. */
                    j->asyncCount = 0;
                    j->extensionPending = false;
                    emit = _extensionPacket( j, cpu, c );
                }
                else
                {
                    /* A malformed sync sequence cannot be decoded as payload. */
                    j->asyncCount = 0;
                    j->extensionPending = false;
                    j->rxedISYNC = false;
                    j->waitInfo = false;
                    j->p = TRACE_UNSYNCED;
                }

                break;

            case TRACE_WAIT_INFO:
                if ( c == 0x01 )
                {
                    _startTraceInfo( j, cpu );
                }
                else if ( c == 0 )
                {
                    j->asyncCount = 1;
                    j->extensionPending = true;
                    j->p = TRACE_ASYNC;
                }
                else
                {
                    /* Other complete packets may occur before Trace Info. */
                    j->p = TRACE_IDLE;
                    replay = true;
                }

                break;

            case TRACE_IDLE:
                if ( j->exceptionAddress )
                {
                    bool addressHeader =
                                c == 0x82 || c == 0x83 || c == 0x85 || c == 0x86 ||
                                c == 0x90 || c == 0x91 || c == 0x92 ||
                                c == 0x95 || c == 0x96 || c == 0x9a || c == 0x9b ||
                                c == 0x9d || c == 0x9e;

                    if ( !addressHeader )
                    {
                        DEBUG( "Exception ADDRESS is not an address packet" EOL );
                        j->exceptionPending = false;
                        j->exceptionAddress = false;
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    j->exceptionAddress = false;
                }

                if ( c == 0 )
                {
                    j->asyncCount = 1;
                    j->extensionPending = true;
                    j->p = TRACE_ASYNC;
                    break;
                }

                if ( c == 0x01 )
                {
                    _startTraceInfo( j, cpu );
                }
                else if ( c == 0x70 )
                {
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0x71 && c <= 0x7f )
                {
                    if ( c & 0x01 )
                    {
                        _stateChange( cpu, EV_CH_EVENT0 );
                    }

                    if ( c & 0x02 )
                    {
                        _stateChange( cpu, EV_CH_EVENT1 );
                    }

                    if ( c & 0x04 )
                    {
                        _stateChange( cpu, EV_CH_EVENT2 );
                    }

                    if ( c & 0x08 )
                    {
                        _stateChange( cpu, EV_CH_EVENT3 );
                    }

                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0xf6 || c == 0xf7 )
                {
                    emit = _emitAtoms( j, cpu, 1, c & 1, c & 1 );
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0xd8 && c <= 0xdb )
                {
                    emit = _emitAtoms( j, cpu, 2, ( uint32_t )( ( c & 2 ) != 0 ) + ( uint32_t )( ( c & 1 ) != 0 ), c & 3 );
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0xf8 )
                {
                    emit = _emitAtoms( j, cpu, 3, ( uint32_t )( ( c & 1 ) != 0 ) + ( uint32_t )( ( c & 2 ) != 0 ) +
                                       ( uint32_t )( ( c & 4 ) != 0 ), c & 7 );
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0xdc && c <= 0xdf )
                {
                    static const uint64_t disposition[4] = { 0x0e, 0x00, 0x0a, 0x05 };
                    static const uint8_t notTaken[4] = { 1, 4, 2, 2 };
                    uint8_t a = c & 3;
                    emit = _emitAtoms( j, cpu, 4, 4 - notTaken[a], disposition[a] );
                    j->p = _returnIdle( j );
                }
                else if ( c == 0xf5 || ( c >= 0xd5 && c <= 0xd7 ) )
                {
                    uint8_t abc = ( ( c & 0x20 ) ? 4 : 0 ) | ( ( c & 2 ) ? 2 : 0 ) | ( c & 1 );
                    static const uint64_t disposition[8] =
                    { 0, 0, 0x0a, 0x15, 0, 0x1e, 0, 0 };
                    static const uint8_t notTaken[8] = { 5, 5, 3, 2, 0, 1, 0, 0 };

                    if ( abc == 1 || abc == 2 || abc == 3 || abc == 5 )
                    {
                        emit = _emitAtoms( j, cpu, 5, 5 - notTaken[abc], disposition[abc] );
                    }
                    else
                    {
                        DEBUG( "Illegal Atom Format 5 header 0x%02x" EOL, c );
                    }

                    j->p = _returnIdle( j );
                }
                else if ( ( c >= 0xc0 && c <= 0xd4 ) || ( c >= 0xe0 && c <= 0xf4 ) )
                {
                    uint32_t total = ( c & 0x1f ) + 4;
                    bool finalN = ( c & 0x20 ) != 0;
                    uint64_t disposition = ( UINT64_C( 1 ) << total ) - 1;

                    if ( finalN )
                    {
                        disposition &= ~( UINT64_C( 1 ) << ( total - 1 ) );
                    }

                    emit = _emitAtoms( j, cpu, total, total - ( finalN ? 1 : 0 ), disposition );
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0xa0 && c <= 0xaf )
                {
                    emit = _startQ( j, cpu, c );
                }
                else if ( c >= 0x90 && c <= 0x93 )
                {
                    if ( c != 0x93 )
                    {
                        emit = _exactMatch( j, cpu, c & 3 );
                    }
                    else
                    {
                        DEBUG( "Reserved Exact Match header 0x93" EOL );
                    }

                    j->p = _returnIdle( j );
                }
                else if ( c == 0x95 || c == 0x96 )
                {
                    _beginShortAddress( j, c == 0x95 ? IS0 : IS1, false, 0 );
                }
                else if ( c == 0x9a || c == 0x9b || c == 0x82 || c == 0x83 )
                {
                    bool withContext = c == 0x82 || c == 0x83;
                    _beginAddress( j, ( c == 0x9b || c == 0x83 ) ? IS1 : IS0,
                                   false, withContext, false, 0, false );
                }
                else if ( c == 0x9d || c == 0x9e || c == 0x85 || c == 0x86 )
                {
                    bool withContext = c == 0x85 || c == 0x86;
                    _beginAddress( j, ( c == 0x9e || c == 0x86 ) ? IS1 : IS0,
                                   true, withContext, false, 0, true );
                }
                else if ( c == 0x80 )
                {
                    /* Context packet with P=0: no information byte follows. */
                    j->haveContext = false;
                    j->contextHasID = false;
                    j->contextHasVMID = false;
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0x81 )
                {
                    j->haveContext = false;
                    j->p = TRACE_GET_CONTEXT;
                }
                else if ( c == 0x02 || c == 0x03 )
                {
                    _startTimestamp( j, cpu, c );
                }
                else if ( c == 0x88 )
                {
                    /* Timestamp Marker is a single-byte packet. */
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0x04 )
                {
                    _stateChange( cpu, EV_CH_TRACESTART );
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0x05 )
                {
                    _stateChange( cpu, EV_CH_FNRETURN );
                    _p0Element( j, cpu );
                    _branchFutureFlush( cpu );
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0x06 )
                {
                    j->p = TRACE_GET_EXCEPTIONINFO1;
                }
                else if ( c == 0x07 )
                {
                    _stateChange( cpu, EV_CH_EXRETURN );

                    if ( j->mProfile )
                    {
                        /* For M profile this is a P0 element in its own right (IHI0064H.a 5.2.8). */
                        _p0Element( j, cpu );
                    }

                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0x08 )
                {
                    /* The implicit-branch Atom precedes the target Address. */
                    j->rxedISYNC = false;
                    j->resync = true;
                    j->resyncAtomSeen = false;
                    j->waitInfo = false;
                    j->p = TRACE_IDLE;
                }
                else if ( c >= 0x20 && c <= 0x27 )
                {
                    cpu->dsync_mark = c & 7;
                    _stateChange( cpu, EV_CH_DATASYNC );
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0x28 && c <= 0x2c )
                {
                    uint8_t atoms = c & 7;
                    cpu->udsync_mark = atoms;
                    _stateChange( cpu, EV_CH_UDATASYNC );

                    if ( atoms )
                    {
                        /* Unnumbered Data Sync Mark implies A E Atoms. */
                        emit = _emitAtoms( j, cpu, atoms, atoms,
                                           ( UINT64_C( 1 ) << atoms ) - 1 );
                    }

                    /* The sync marker is reportable even when A is zero. */
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0x2d )
                {
                    j->value = 0;
                    j->idx = 0;
                    j->p = TRACE_COMMIT;
                }
                else if ( c == 0x2e || c == 0x2f )
                {
                    j->value = 0;
                    j->idx = 0;
                    j->ex0 = c & 1;
                    j->p = TRACE_CANCEL;
                }
                else if ( c >= 0x30 && c <= 0x33 )
                {
                    emit = _cancelAtoms( j, cpu, c );
                    _mispredictElement( cpu );
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0x34 && c <= 0x37 )
                {
                    emit = _cancelAtoms( j, cpu, c );
                    _cancelElements( j, cpu, 1, true );
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c >= 0x38 && c <= 0x3f )
                {
                    uint32_t cancels = 2 + ( ( c >> 1 ) & 3 );

                    if ( c & 1 )
                    {
                        emit = _emitAtoms( j, cpu, 1, 1, 1 );
                    }

                    _cancelElements( j, cpu, cancels, true );
                    emit = true;
                    j->p = _returnIdle( j );
                }
                else if ( c == 0x0c || c == 0x0d )
                {
                    j->ccFormat = 2;
                    j->ccCommitPresent = ( c & 1 ) != 0; /* F selects the commit interpretation. */
                    j->idx = 0;
                    j->p = TRACE_GET_CYCLECOUNT;
                }
                else if ( c == 0x0e || c == 0x0f )
                {
                    j->ccFormat = 1;
                    j->ccUnknown = ( c & 1 ) != 0;
                    j->ccCommitPresent = !j->commitOption;
                    j->value = 0;
                    j->idx = 0;

                    if ( j->ccCommitPresent )
                    {
                        j->p = TRACE_GET_CC_COMMIT;
                    }
                    else if ( j->ccUnknown )
                    {
                        _setCycleCount( j, cpu, 0, false );
                        j->p = _returnIdle( j );
                        emit = true;
                    }
                    else
                    {
                        j->p = TRACE_GET_CC_COUNT;
                    }
                }
                else if ( c >= 0x10 && c <= 0x1f )
                {
                    if ( !j->commitOption )
                    {
                        uint32_t commits = ( ( c >> 2 ) & 3 ) + 1;
                        _commitElement( cpu, commits );
                        j->spec = commits > j->spec ? 0 : j->spec - commits;
                    }

                    _syncP0State( j, cpu );
                    _setCycleCount( j, cpu, j->cyct + ( c & 3 ), true );
                    j->p = _returnIdle( j );
                    emit = true;
                }
                else if ( c >= 0x40 && c <= 0x42 )
                {
                    /* Conditional Instruction Format 2. */
                    uint8_t ci = c & 3;
                    _beginConditional( j, cpu );

                    if ( ci == 0 )
                    {
                        _conditionalC( j, cpu );
                    }
                    else if ( ci == 1 )
                    {
                        cpu->condCCount = 1;
                    }
                    else
                    {
                        _conditionalC( j, cpu );
                        cpu->condCCount++;       /* Same key as the first C. */
                    }

                    emit = _conditionalEvent( j, cpu );
                }
                else if ( c == 0x43 )
                {
                    _beginConditional( j, cpu );
                    cpu->condFlush = true;
                    emit = _conditionalEvent( j, cpu );
                }
                else if ( c >= 0x44 && c <= 0x46 )
                {
                    /* Conditional Result Format 4: one R, key decremented. */
                    uint8_t token = c & 3;

                    if ( token == 3 )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                    }
                    else
                    {
                        uint32_t result;
                        _beginConditional( j, cpu );

                        if ( !_conditionalTokenResult( j, token, 2, &result ) )
                        {
                            j->rxedISYNC = false;
                            j->p = TRACE_UNSYNCED;
                        }
                        else
                        {
                            j->condRKey = ( j->condRKey + j->condKeyMax - 1 ) % j->condKeyMax;
                            _conditionalResult( j, cpu, j->condRKey, result );
                            emit = _conditionalEvent( j, cpu );
                        }
                    }
                }
                else if ( c == 0x47 || c == 0x4b || c == 0x4f )
                {
                    DEBUG( "Reserved conditional header 0x%02x" EOL, c );
                    j->rxedISYNC = false;
                    j->p = TRACE_UNSYNCED;
                }
                else if ( c >= 0x48 && c <= 0x4e )
                {
                    /* Conditional Result Format 2. */
                    uint8_t token = c & 3;

                    if ( token == 3 )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                    }
                    else
                    {
                        uint32_t result;
                        _beginConditional( j, cpu );

                        if ( !_conditionalTokenResult( j, token, 2, &result ) )
                        {
                            j->rxedISYNC = false;
                            j->p = TRACE_UNSYNCED;
                        }
                        else
                        {
                            j->condRKey = ( j->condRKey + 1 + ( ( c >> 2 ) & 1 ) ) % j->condKeyMax;
                            _resolveConditional( j, cpu );
                            _conditionalResult( j, cpu, j->condRKey, result );
                            emit = _conditionalEvent( j, cpu );
                        }
                    }
                }
                else if ( c >= 0x50 && c <= 0x5f )
                {
                    _beginConditional( j, cpu );
                    j->value = ( uint64_t )( c & 0x0f ) << 8;
                    j->p = TRACE_GET_COND_RESULT3;
                }
                else if ( c >= 0x68 && c <= 0x6b )
                {
                    _beginConditional( j, cpu );
                    j->condSets = 2;
                    j->condCI = ( c >> 1 ) & 1;
                    j->condNextCI = c & 1;
                    j->idx = 0;
                    j->p = TRACE_GET_COND_RESULT1;
                }
                else if ( c == 0x6c )
                {
                    _beginConditional( j, cpu );
                    j->value = 0;
                    j->idx = 0;
                    j->p = TRACE_GET_COND_KEY;
                }
                else if ( c == 0x6d )
                {
                    _beginConditional( j, cpu );
                    j->p = TRACE_GET_COND_SINGLE;
                }
                else if ( c == 0x6e || c == 0x6f )
                {
                    _beginConditional( j, cpu );
                    j->condSets = 1;
                    j->condCI = c & 1;
                    j->idx = 0;
                    j->p = TRACE_GET_COND_RESULT1;
                }
                else if ( c >= 0x60 && c <= 0x67 )
                {
                    DEBUG( "Reserved conditional header 0x%02x" EOL, c );
                    j->rxedISYNC = false;
                    j->p = TRACE_UNSYNCED;
                }
                else
                {
                    DEBUG( "Unknown or reserved element 0x%02x in TRACE_IDLE" EOL, c );
                    j->p = _returnIdle( j );
                }

                break;

            case TRACE_GET_INFO_PLCTL:
            case TRACE_GET_INFO_INFO:
            case TRACE_GET_INFO_KEY:
            case TRACE_GET_INFO_SPEC:
            case TRACE_GET_INFO_CYCT:
                emit = _infoByte( j, cpu, c );
                break;

            case TRACE_GET_TIMESTAMP:
                emit = _timestampByte( j, cpu, c );
                break;

            case TRACE_GET_TS_CC:
                emit = _timestampCountByte( j, cpu, c );
                break;

            case TRACE_COMMIT:
                {
                    bool last;

                    if ( !_variableByte( j, c, 9, &last ) )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    if ( last )
                    {
                        if ( j->value == 0 || j->value > UINT32_MAX )
                        {
                            DEBUG( "Commit count must be nonzero and representable" EOL );
                            j->rxedISYNC = false;
                            j->p = TRACE_UNSYNCED;
                            break;
                        }

                        _commitElement( cpu, ( uint32_t )j->value );
                        j->spec = j->value > j->spec ? 0 : j->spec - ( uint32_t )j->value;
                        _syncP0State( j, cpu );
                        j->p = _returnIdle( j );
                        emit = true;
                    }

                    break;
                }

            case TRACE_CANCEL:
                {
                    bool last;

                    if ( !_variableByte( j, c, 9, &last ) )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    if ( last )
                    {
                        if ( j->value == 0 || j->value > UINT32_MAX )
                        {
                            DEBUG( "Cancel count must be nonzero and representable" EOL );
                            j->rxedISYNC = false;
                            j->p = TRACE_UNSYNCED;
                            break;
                        }

                        _cancelElements( j, cpu, ( uint32_t )j->value, j->ex0 != 0 );
                        j->resync = false;
                        j->resyncAtomSeen = false;
                        emit = true;
                        j->p = _returnIdle( j );
                    }

                    break;
                }

            case TRACE_GET_CYCLECOUNT: /* Format 2: exactly one payload byte. */
                if ( j->ccFormat == 2 )
                {
                    uint8_t aaaa = c >> 4;
                    int commits;

                    /* The header F bit is stored in ccCommitPresent. */
                    if ( j->ccCommitPresent )
                    {
                        commits = ( int )j->maxSpecDepth + aaaa - 15;
                    }
                    else
                    {
                        commits = aaaa + 1;
                    }

                    if ( commits < 0 )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    if ( commits > 0 )
                    {
                        _commitElement( cpu, ( uint32_t )commits );
                        j->spec = ( uint32_t )commits > j->spec ? 0 : j->spec - ( uint32_t )commits;
                    }

                    _syncP0State( j, cpu );
                    _setCycleCount( j, cpu, j->cyct + ( c & 0x0f ), true );
                    j->p = _returnIdle( j );
                    emit = true;
                }

                break;

            case TRACE_GET_CC_COMMIT:
                {
                    bool last;

                    if ( !_variableByte( j, c, 9, &last ) )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    if ( last )
                    {
                        if ( j->value > UINT32_MAX )
                        {
                            j->rxedISYNC = false;
                            j->p = TRACE_UNSYNCED;
                            break;
                        }

                        _commitElement( cpu, ( uint32_t )j->value );
                        j->spec = j->value > j->spec ? 0 : j->spec - ( uint32_t )j->value;
                        _syncP0State( j, cpu );

                        if ( j->ccUnknown )
                        {
                            _setCycleCount( j, cpu, 0, false );
                            j->p = _returnIdle( j );
                            emit = true;
                        }
                        else
                        {
                            j->value = 0;
                            j->idx = 0;
                            j->p = TRACE_GET_CC_COUNT;
                        }
                    }

                    break;
                }

            case TRACE_GET_CC_COUNT:
                {
                    bool last;

                    if ( j->idx == 2 )
                    {
                        j->value |= ( uint64_t )( c & 0x3f ) << 14;
                        j->idx = 3;
                        last = true;
                    }
                    else if ( !_variableByte( j, c, 3, &last ) )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    if ( last )
                    {
                        _setCycleCount( j, cpu, j->cyct + j->value, true );
                        j->p = _returnIdle( j );
                        emit = true;
                    }

                    break;
                }

            case TRACE_GET_SHORT_ADDR:
            case TRACE_GET_32BIT_ADDR:
            case TRACE_GET_64BIT_ADDR:
            case TRACE_GET_Q_SHORT_ADDR:
            case TRACE_GET_Q_LONG_ADDR:
                emit = _addressByte( j, cpu, c );
                break;

            case TRACE_GET_Q_COUNT:
                emit = _qByte( j, cpu, c );
                break;

            case TRACE_GET_CONTEXT:
                emit = _contextInfo( j, cpu, c );
                break;

            case TRACE_GET_VCONTEXT:
                emit = _contextByte( j, cpu, c, true );
                break;

            case TRACE_GET_CONTEXT_ID:
                emit = _contextByte( j, cpu, c, false );
                break;

            case TRACE_GET_EXCEPTIONINFO1:
                j->ex0 = c;
                j->exceptionEE = ( ( c & 0x40 ) >> 5 ) | ( c & 1 );
                j->exceptionType = ( c >> 1 ) & 0x1f;
                j->exceptionSerious = false;

                if ( c & 0x80 )
                {
                    j->p = TRACE_GET_EXCEPTIONINFO2;
                }
                else
                {
                    if ( j->exceptionEE != 1 && j->exceptionEE != 2 )
                    {
                        DEBUG( "Reserved Exception E1:E0 encoding" EOL );
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                    }
                    else
                    {
                        j->exceptionPending = true;
                        j->exceptionAddress = true;
                        j->addressEmit = j->exceptionEE == 2;
                        j->p = TRACE_IDLE;
                    }
                }

                break;

            case TRACE_GET_EXCEPTIONINFO2:
                j->exceptionType |= ( uint16_t )( c & 0x1f ) << 5;
                j->exceptionSerious = ( c & 0x20 ) != 0;

                if ( j->exceptionEE != 1 && j->exceptionEE != 2 )
                {
                    DEBUG( "Reserved Exception E1:E0 encoding" EOL );
                    j->rxedISYNC = false;
                    j->p = TRACE_UNSYNCED;
                }
                else
                {
                    j->exceptionPending = true;
                    j->exceptionAddress = true;
                    j->addressEmit = j->exceptionEE == 2;
                    j->p = TRACE_IDLE;
                }

                break;

            case TRACE_GET_EXCEPTION_ADDR:
                /* The address header is handled by TRACE_IDLE with this flag. */
                j->exceptionAddress = true;
                j->p = TRACE_IDLE;
                replay = true;
                break;

            case TRACE_GET_COND_KEY:
                {
                    bool last;

                    if ( !_variableByte( j, c, 9, &last ) )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    if ( last )
                    {
                        uint32_t key;

                        if ( ! _condKeyValid( j, j->value ) )
                        {
                            j->rxedISYNC = false;
                            j->p = TRACE_UNSYNCED;
                            break;
                        }

                        key = ( uint32_t )j->value;

                        if ( key >= j->condKeyMax )
                        {
                            j->condCKey = _condNextKey( j, j->condCKey );
                        }
                        else
                        {
                            j->condCKey = key;
                        }

                        cpu->condCCount = 1;
                        cpu->condCKey = j->condCKey;
                        emit = _conditionalEvent( j, cpu );
                        /* The emitted C element carries the explicit key, even
                         * when a special key only advances the normal key state. */
                        cpu->condCKey = key;
                    }

                    break;
                }

            case TRACE_GET_COND_RESULT1:
                {
                    if ( j->idx >= 9 )
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    if ( j->idx == 0 )
                    {
                        /* The first byte contains RESULT and KEY[2:0]. */
                        j->value = ( c >> 4 ) & 7;
                        j->condResult = c & 0x0f;
                    }
                    else
                    {
                        /* Following bytes contain successive KEY[9:3] groups. */
                        j->value |= ( uint64_t )( c & 0x7f ) << ( 3 + ( j->idx - 1 ) * 7 );
                    }

                    if ( c & 0x80 )
                    {
                        j->idx++;
                        break;
                    }

                    {
                        uint64_t key = j->value;
                        uint32_t result = j->condResult;

                        if ( ! _condKeyValid( j, key ) ||
                                ( j->condCI && key >= j->condKeyMax ) ||
                                ( j->condPassFail && ( result & 0x0e ) != 0 ) )
                        {
                            j->rxedISYNC = false;
                            j->p = TRACE_UNSYNCED;
                            break;
                        }

                        if ( j->condPassFail )
                        {
                            result &= 1;
                        }

                        _conditionalResult( j, cpu, ( uint32_t )key, result );

                        if ( j->condCI )
                        {
                            _resolveConditional( j, cpu );
                        }
                    }

                    if ( j->condSets > 1 )
                    {
                        j->condSets--;
                        j->condCI = j->condNextCI;
                        j->idx = 0;
                        j->value = 0;
                    }
                    else
                    {
                        emit = _conditionalEvent( j, cpu );
                    }

                    break;
                }

            case TRACE_GET_COND_RESULT3:
                {
                    /* The header supplied TOKEN[11:8], the payload TOKEN[7:0]. */
                    uint16_t tokens = ( uint16_t )( j->value | c );
                    unsigned bit = 0;
                    bool valid = true;

                    while ( bit < 12 )
                    {
                        uint8_t token2 = ( tokens >> bit ) & 3;
                        uint32_t token = token2;
                        uint32_t result;
                        unsigned width = 2;

                        if ( !j->condPassFail && token2 == 3 && bit + 4 <= 12 )
                        {
                            token = ( tokens >> bit ) & 0x0f;
                            width = 4;

                            /* In APSR mode, a 4-bit token whose upper two bits
                             * are 11 is null padding, not another flag value. */
                            if ( token == 0x0f )
                            {
                                bit += width;
                                continue;
                            }
                        }
                        else if ( token2 == 3 )
                        {
                            /* Null token or padding.  Pass/fail tokens are always
                             * two bits wide and never use four-bit extension. */
                            bit += width;
                            continue;
                        }

                        bit += width;

                        if ( !_conditionalTokenResult( j, token, width, &result ) )
                        {
                            valid = false;
                            break;
                        }

                        j->condRKey = _condNextKey( j, j->condRKey );
                        _resolveConditional( j, cpu );
                        _conditionalResult( j, cpu, j->condRKey, result );
                    }

                    if ( valid )
                    {
                        emit = _conditionalEvent( j, cpu );
                    }
                    else
                    {
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                    }

                    break;
                }

            case TRACE_GET_COND_SINGLE:
                {
                    uint8_t num = c & 0x3f;
                    bool finalC = ( c & 0x40 ) != 0;

                    if ( num == 0 && !finalC )
                    {
                        DEBUG( "Reserved Conditional Instruction Format 3 payload" EOL );
                        j->rxedISYNC = false;
                        j->p = TRACE_UNSYNCED;
                        break;
                    }

                    for ( unsigned n = 0; n < num; n++ )
                    {
                        _conditionalC( j, cpu );
                    }

                    if ( finalC )
                    {
                        cpu->condCCount++;   /* Same key as the preceding C. */
                    }

                    emit = _conditionalEvent( j, cpu );
                    break;
                }

            case TRACE_EXTENSION:
                emit = _extensionPacket( j, cpu, c );
                break;

            default:
                DEBUG( "Unhandled ETMv4 decoder state %d" EOL, j->p );
                j->rxedISYNC = false;
                j->p = TRACE_UNSYNCED;
                break;
        }
    }

    return emit && !j->waitInfo && ( j->rxedISYNC || ( j->resync && j->resyncAtomSeen ) );
}

static void _pumpDestroy( struct TRACEDecoderEngine *e )
{
    assert( e );
    free( e );
}

static bool _synced( struct TRACEDecoderEngine *e )
{
    assert( e );
    return ( ( struct ETM4DecodeState * )e )->rxedISYNC;
}

static void _forceSync( struct TRACEDecoderEngine *e, bool isSynced )
{
    struct ETM4DecodeState *j = ( struct ETM4DecodeState * )e;
    assert( j );
    j->p = isSynced ? TRACE_IDLE : TRACE_UNSYNCED;
    j->rxedISYNC = isSynced;
    j->waitInfo = false;
    j->resync = false;
    j->resyncAtomSeen = false;
    j->exceptionPending = false;
    j->exceptionAddress = false;
    j->asyncCount = 0;
    j->extensionPending = false;
}

struct TRACEDecoderEngine *ETM4DecoderPumpCreate( void )
{
    struct ETM4DecodeState *j = calloc( 1, sizeof( *j ) );
    assert( j );
    j->e.action = _pumpAction;
    j->e.destroy = _pumpDestroy;
    j->e.synced = _synced;
    j->e.forceSync = _forceSync;
    j->p = TRACE_UNSYNCED;
    j->vmidBytes = 4;
    j->timestampBits = 64;
    j->commitOption = false;
    j->maxSpecDepth = 32;
    j->p0KeyMax = 32;
    j->condKeyMax = 32;
    j->condSpecialKeys = 0;
    j->condPassFail = false;
    j->qImpliedExact = 0xff;
    return &j->e;
}

void ETM4DecoderSetSpeculation( struct TRACEDecoderEngine *e, uint32_t maxSpecDepth, bool mProfile )
{
    struct ETM4DecodeState *j = ( struct ETM4DecodeState * )e;
    assert( j );
    assert( maxSpecDepth != 0 );
    j->maxSpecDepth = maxSpecDepth;
    j->mProfile = mProfile;
}

void ETM4DecoderConfigure( struct TRACEDecoderEngine *e, uint8_t vmidBytes,
                           uint8_t timestampBits, bool commitOption,
                           uint32_t maxSpecDepth, uint32_t p0KeyMax,
                           uint32_t condKeyMax, uint32_t condSpecialKeys,
                           bool condPassFail )
{
    struct ETM4DecodeState *j = ( struct ETM4DecodeState * )e;
    assert( j );
    assert( vmidBytes == 0 || vmidBytes == 1 || vmidBytes == 2 || vmidBytes == 4 );
    assert( timestampBits == 48 || timestampBits == 64 );
    assert( maxSpecDepth != 0 );
    assert( p0KeyMax != 0 );
    assert( condKeyMax != 0 );
    assert( ( uint64_t )condKeyMax + condSpecialKeys <= UINT32_MAX );
    j->vmidBytes = vmidBytes;
    j->timestampBits = timestampBits;
    j->commitOption = commitOption;
    j->maxSpecDepth = maxSpecDepth;
    j->p0KeyMax = p0KeyMax;
    j->condKeyMax = condKeyMax;
    j->condSpecialKeys = condSpecialKeys;
    j->condPassFail = condPassFail;
}
