/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * TRACE Decoder Module
 * ====================
 *
 * Implementation of ITM/DWT decode according to the specification in Appendix D4
 * of the ARMv7-M Architecture Refrence Manual document available
 * from https://static.docs.arm.com/ddi0403/e/DDI0403E_B_armv7m_arm.pdf
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include "msgDecoder.h"
#include "traceDecoder.h"
#include "generics.h"

/* Individual trace decoders defined in their own file */
extern struct TRACEDecoderEngine *ETM35DecoderPumpCreate( void );
extern struct TRACEDecoderEngine *MTBDecoderPumpCreate( void );
extern struct TRACEDecoderEngine *ETM4DecoderPumpCreate( void );
extern void ETM4DecoderConfigure( struct TRACEDecoderEngine *e, uint8_t vmidBytes,
                                  uint8_t timestampBits, bool commitOption,
                                  uint32_t maxSpecDepth, uint32_t p0KeyMax,
                                  uint32_t condKeyMax, uint32_t condSpecialKeys,
                                  bool condPassFail );

extern void ETM4DecoderSetSpeculation( struct TRACEDecoderEngine *e, uint32_t maxSpecDepth, bool mProfile );
extern void ETM35DecoderConfigure( struct TRACEDecoderEngine *e, bool mProfile, bool cycleAccurate, uint8_t contextBytes,
                                   bool dataAddress, bool dataValue, bool dataOnly, bool timestampGray );

static struct TRACEDecoderEngine *( *_engine[TRACE_PROT_NUM] )( void ) = { ETM35DecoderPumpCreate, MTBDecoderPumpCreate, ETM4DecoderPumpCreate };
static const char *TRACEprotocolString[TRACE_PROT_NUM] = { TRACEprotocolStrings };

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Speculation
//
// An ETMv4 source with a maximum speculation depth that is not zero reports what the PE has done before it is known
// that it will stand. Each P0 element (Atom, Q, Exception and, for M profile, Exception Return) is speculative until
// a Commit element confirms it, or a Cancel element takes it away again along with everything that came after it. A
// Mispredict element reverses the most recent Atom. (IHI0064H.a sections 2.6.1 and 5.2.18 to 5.2.20, and Table 5-9
// for what a cancellation takes with it.)
//
// What the decoder reports is held here, in order, until its fate is known, so that whatever is using the decoder only
// ever sees what was architecturally executed and need know nothing about any of this.
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
#define CH(x) ( UINT64_C( 1 ) << ( x ) )

/* The speculation resolution elements themselves, which are acted on here and go no further */
#define SPEC_RESOLVE ( CH( EV_CH_COMMIT ) | CH( EV_CH_CANCELLED ) | CH( EV_CH_MISPREDICT ) )

/* Things that a cancellation does not take away, even when they are in the part of the stream that it removes */
#define SPEC_KEEP ( CH( EV_CH_CYCLECOUNT ) | CH( EV_CH_OVERFLOW ) | CH( EV_CH_DISCARD ) | CH( EV_CH_EVENT0 ) | CH( EV_CH_EVENT1 ) | \
                    CH( EV_CH_EVENT2 ) | CH( EV_CH_EVENT3 ) | CH( EV_CH_DATASYNC ) | CH( EV_CH_UDATASYNC ) | CH( EV_CH_TSTAMP ) | \
                    CH( EV_CH_TRIGGER ) | CH( EV_CH_CLOCKSPEED ) )

struct specEntry
{
    struct TRACECPUState s;              /* What was reported */
    uint32_t p0;                         /* Number of P0 elements in it */
    bool committed;                      /* They have been committed (or there are none) */
    bool dead;                           /* Cancelled, with nothing left in it to report */
};

struct TRACESpeculation
{
    struct specEntry *q;                 /* What is held, oldest first */
    unsigned int n;
    unsigned int cap;
    uint32_t unseen;                     /* Uncommitted P0 elements from before we started listening */
    uint64_t carry;                      /* Changes that the last callback did not collect */
    bool lost;                           /* A cancel reached back to before we started listening */
    bool mProfile;
};

// ====================================================================================================
static bool _specHasAtoms( const struct specEntry *e )
{
    return ( !e->dead ) && ( e->s.changeRecord & CH( EV_CH_ENATOMS ) ) && ( e->s.eatoms + e->s.natoms );
}
// ====================================================================================================
static void _specSetAtoms( struct specEntry *e, uint32_t total, uint64_t disposition )

/* Make this entry hold total atoms, with outcomes as given (oldest in the least significant bit) */

{
    uint32_t executed = 0;

    disposition &= ( total >= 64 ) ? UINT64_MAX : ( ( UINT64_C( 1 ) << total ) - 1 );

    for ( uint32_t b = 0; b < total && b < 64; b++ )
    {
        executed += ( disposition >> b ) & 1;
    }

    e->s.disposition = disposition;
    e->s.eatoms = executed;
    e->s.natoms = total - executed;
    e->p0 = total;
}
// ====================================================================================================
static struct specEntry *_specInsert( struct TRACESpeculation *sp, unsigned int at )

/* Open up a slot at the given position */

{
    if ( sp->n == sp->cap )
    {
        sp->cap = sp->cap ? sp->cap * 2 : 16;
        sp->q = ( struct specEntry * )realloc( sp->q, sp->cap * sizeof( struct specEntry ) );
        assert( sp->q );
    }

    memmove( &sp->q[at + 1], &sp->q[at], ( sp->n - at ) * sizeof( struct specEntry ) );
    sp->n++;
    return &sp->q[at];
}
// ====================================================================================================
static void _specDiscard( struct specEntry *e )

/* This entry is in a part of the stream that has been cancelled. There are things that survive that. */

{
    e->s.changeRecord &= SPEC_KEEP;
    e->s.eatoms = e->s.natoms = 0;
    e->p0 = 0;
    e->committed = true;
    e->dead = ( e->s.changeRecord == 0 );
}
// ====================================================================================================
static void _specDeliver( struct TRACEDecoder *i, const struct specEntry *e, traceDecodeCB cb, void *d )
{
    i->cpu = e->s;
    i->cpu.changeRecord |= i->spec->carry;
    cb( d );
    i->spec->carry = i->cpu.changeRecord;
}
// ====================================================================================================
static void _specSplit( struct TRACESpeculation *sp, unsigned int at, uint32_t first )

/* Divide an entry holding atoms into two, the older of which gets the first so many of them and everything else */

{
    struct specEntry *a = _specInsert( sp, at );
    struct specEntry *b = &sp->q[at + 1];
    uint32_t total = b->s.eatoms + b->s.natoms;
    uint64_t disposition = b->s.disposition;

    *a = *b;
    _specSetAtoms( a, first, disposition );
    b->s.changeRecord = CH( EV_CH_ENATOMS );
    _specSetAtoms( b, total - first, disposition >> first );
}
// ====================================================================================================
static void _specCommit( struct TRACESpeculation *sp, uint32_t count )

/* The oldest so many uncommitted P0 elements are now certain */

{
    uint32_t take = ( count < sp->unseen ) ? count : sp->unseen;

    sp->unseen -= take;
    count -= take;

    for ( unsigned int k = 0; ( k < sp->n ) && count; k++ )
    {
        struct specEntry *e = &sp->q[k];

        if ( e->dead || e->committed )
        {
            continue;
        }

        if ( _specHasAtoms( e ) && ( e->p0 > count ) )
        {
            _specSplit( sp, k, count );
            sp->q[k].committed = true;
            count = 0;
        }
        else
        {
            e->committed = true;
            count -= ( e->p0 < count ) ? e->p0 : count;
        }
    }

    /* Anything left over was for elements that are not held; either they were from before we were listening */
    /* and not counted, or the source is configured with more speculation than we were told about.           */
}
// ====================================================================================================
static uint32_t _specCancel( struct TRACESpeculation *sp, uint32_t count )

/* The youngest so many uncommitted P0 elements, and what came after the oldest of them, did not happen. */
/* Returns the number that could not be taken back, because they have already been reported.              */

{
    int k;

    for ( k = ( int )sp->n - 1; ( k >= 0 ) && count; k-- )
    {
        struct specEntry *e = &sp->q[k];

        if ( e->dead )
        {
            continue;
        }

        if ( !e->p0 )
        {
            _specDiscard( e );
            continue;
        }

        if ( e->committed )
        {
            /* Not something that can be cancelled */
            return count;
        }

        if ( _specHasAtoms( e ) && ( e->p0 > count ) )
        {
            /* Only the youngest of these go */
            _specSetAtoms( e, e->p0 - count, e->s.disposition );
            return 0;
        }

        count -= e->p0;
        _specDiscard( e );
    }

    if ( count && sp->unseen )
    {
        /* Execution has gone back to somewhere that we never saw it get to */
        uint32_t take = ( count < sp->unseen ) ? count : sp->unseen;
        sp->unseen -= take;
        count -= take;
        sp->lost = true;
    }

    return count;
}
// ====================================================================================================
static void _specMispredict( struct TRACESpeculation *sp )

/* The most recent atom was wrong. Any address given since then was for where it did not go. */

{
    for ( int k = ( int )sp->n - 1; k >= 0; k-- )
    {
        struct specEntry *e = &sp->q[k];

        if ( _specHasAtoms( e ) )
        {
            _specSetAtoms( e, e->p0, e->s.disposition ^ ( UINT64_C( 1 ) << ( e->p0 - 1 ) ) );

            for ( unsigned int y = k + 1; y < sp->n; y++ )
            {
                struct specEntry *f = &sp->q[y];

                if ( ( !f->dead ) && ( !f->p0 ) && ( f->s.changeRecord & CH( EV_CH_ADDRESS ) ) )
                {
                    f->s.changeRecord &= ~CH( EV_CH_ADDRESS );
                    f->dead = ( f->s.changeRecord == 0 );
                }
            }

            return;
        }
    }
}
// ====================================================================================================
static void _specRelease( struct TRACEDecoder *i, bool all, traceDecodeCB cb, void *d )

/* Report what is now certain. With all set there is no more to come, so report the rest as well, flagged. */

{
    struct TRACESpeculation *sp = i->spec;
    int latest = -1;
    unsigned int k;
    bool flagged = false;

    if ( !all )
    {
        /* A mispredict applies to the most recent atom, and is allowed to arrive after that atom has been committed. */
        /* The youngest committed atom is the one that it would land on if everything after it were cancelled, so it */
        /* has to wait here until a younger one has been committed in its turn.                                      */
        for ( int y = ( int )sp->n - 1; y >= 0; y-- )
        {
            if ( _specHasAtoms( &sp->q[y] ) && sp->q[y].committed )
            {
                latest = y;
                break;
            }
        }

        if ( ( latest >= 0 ) && ( sp->q[latest].p0 > 1 ) )
        {
            _specSplit( sp, latest, sp->q[latest].p0 - 1 );
            sp->q[latest].committed = sp->q[latest + 1].committed = true;
            latest++;
        }
    }

    for ( k = 0; k < sp->n; k++ )
    {
        struct specEntry *e = &sp->q[k];

        if ( e->dead )
        {
            continue;
        }

        if ( !all && ( ( !e->committed ) || ( ( int )k == latest ) ) )
        {
            break;
        }

        if ( ( !e->committed ) && ( !flagged ) )
        {
            e->s.speculative = true;
            e->s.changeRecord |= CH( EV_CH_SPECULATIVE );
            flagged = true;
        }

        _specDeliver( i, e, cb, d );
    }

    if ( k )
    {
        memmove( sp->q, &sp->q[k], ( sp->n - k ) * sizeof( struct specEntry ) );
        sp->n -= k;
    }
}
// ====================================================================================================
static void _specReport( struct TRACEDecoder *i, traceDecodeCB cb, void *d )

/* The decoder has something to report. Work out what it means for what is being held, and pass on what can be. */

{
    struct TRACESpeculation *sp = i->spec;
    struct TRACECPUState live = i->cpu;
    uint64_t ch = live.changeRecord;
    uint64_t content = ch & ~( SPEC_RESOLVE | CH( EV_CH_TRACEINFO ) | CH( EV_CH_BRANCH_FUTURE_FLUSH ) );
    uint32_t commits = ( ch & CH( EV_CH_COMMIT ) ) ? live.commitCount : 0;
    uint32_t cancels = ( ch & CH( EV_CH_CANCELLED ) ) ? live.cancelCount : 0;
    uint32_t late = 0;

    if ( ( ch & CH( EV_CH_MISPREDICT ) ) && ( !live.condCCount ) && ( !live.condRCount ) )
    {
        /* The conditional flush that goes with a mispredict is of no interest to anyone if nothing else is */
        content &= ~CH( EV_CH_CONDITIONAL );
    }

    if ( content & ( CH( EV_CH_OVERFLOW ) | CH( EV_CH_DISCARD ) ) )
    {
        /* Whatever has not been resolved by now is not going to be */
        _specRelease( i, true, cb, d );
        sp->unseen = 0;
        commits = cancels = 0;
        ch &= ~CH( EV_CH_MISPREDICT );
    }

    if ( ch & CH( EV_CH_TRACEINFO ) )
    {
        /* The source says how many elements it has outstanding. If that is more than are held here then the */
        /* difference is from before we were listening; they will be resolved without us having seen them.  */
        uint32_t held = sp->unseen;

        for ( unsigned int k = 0; k < sp->n; k++ )
        {
            held += ( ( !sp->q[k].dead ) && ( !sp->q[k].committed ) ) ? sp->q[k].p0 : 0;
        }

        if ( live.specDepth > held )
        {
            sp->unseen += live.specDepth - held;
        }
        else if ( live.specDepth < held )
        {
            _specCommit( sp, held - live.specDepth );
        }
    }

    if ( content )
    {
        struct specEntry *e = _specInsert( sp, sp->n );
        uint32_t p0 = 0;

        e->s = live;
        e->s.changeRecord = content;
        e->s.commitCount = e->s.cancelCount = 0;
        e->s.mispredict = false;
        e->s.speculative = false;
        e->dead = false;

        if ( content & CH( EV_CH_ENATOMS ) )
        {
            p0 = live.eatoms + live.natoms;
        }
        else
        {
            p0 += ( content & CH( EV_CH_Q ) ) ? 1 : 0;
            p0 += ( content & CH( EV_CH_EX_ENTRY ) ) ? 1 : 0;
            p0 += ( content & CH( EV_CH_FNRETURN ) ) ? 1 : 0;
            p0 += ( ( content & CH( EV_CH_EXRETURN ) ) && sp->mProfile ) ? 1 : 0;
        }

        e->p0 = p0;
        e->committed = ( p0 == 0 );
    }

    if ( cancels )
    {
        late = _specCancel( sp, cancels );
    }

    if ( ch & CH( EV_CH_MISPREDICT ) )
    {
        _specMispredict( sp );
    }

    if ( commits )
    {
        _specCommit( sp, commits );
    }

    _specRelease( i, false, cb, d );

    if ( late || sp->lost )
    {
        /* Cancelled, but already reported; the source speculates more deeply than we were told. Or cancelled, but never seen. */
        struct specEntry w;

        w.s = live;
        w.s.changeRecord = ( late ? CH( EV_CH_CANCELLED ) : 0 ) | ( sp->lost ? CH( EV_CH_SPECLOST ) : 0 );
        sp->lost = false;
        w.s.cancelCount = late;
        w.s.commitCount = 0;
        w.s.speculative = false;
        w.p0 = 0;
        w.committed = true;
        w.dead = false;
        _specDeliver( i, &w, cb, d );
    }

    /* Leave the decoder with its own view of things */
    i->cpu = live;
    i->cpu.changeRecord = 0;
}
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Externally available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
const char *TRACEDecodeGetProtocolName( enum TRACEprotocol protocol )

{
    assert( protocol < TRACE_PROT_LIST_END );
    return TRACEprotocolString[ protocol ];
}
// ====================================================================================================
void TRACEDecoderZeroStats( struct TRACEDecoder *i )

{
    assert( i );
    memset( &i->stats, 0, sizeof( struct TRACEDecoderStats ) );
}
// ====================================================================================================
bool TRACEDecoderIsSynced( struct TRACEDecoder *i )

{
    assert( i );
    assert( i->engine );
    return i->engine->synced( i->engine );
}
// ====================================================================================================
struct TRACEDecoderStats *TRACEDecoderGetStats( struct TRACEDecoder *i )
{
    assert( i );
    return &i->stats;
}
// ====================================================================================================
struct TRACECPUState *TRACECPUState( struct TRACEDecoder *i )
{
    return &i->cpu;
}
// ====================================================================================================
const char *TRACEExceptionName( int exceptionNumber )

{
    return ( ( char *[] )
    {"???", "PE Reset", "NMI", "HardFault", "MemManage", "BusFault", "UsageFault", "SecureFault", "???", "???", "???", "SVC", "Debug Monitor", "???", "PendSV", "SysTick", "IRQ"
    } )[( exceptionNumber < 16 ) ? exceptionNumber : 16];
}
// ====================================================================================================
const char *TRACEExceptionNameM( int exceptionNumber, char *scratch, size_t scratchLen )

/* Name of an ARMv7-M exception from its number; 16 upwards are the external interrupts */

{
    if ( ( exceptionNumber >= 0 ) && ( exceptionNumber < 16 ) )
    {
        return TRACEExceptionName( exceptionNumber );
    }

    snprintf( scratch, scratchLen, "IRQ%d", exceptionNumber - 16 );
    return scratch;
}
// ====================================================================================================
const char *TRACEExceptionNameETM4M( int exceptionNumber, char *scratch, size_t scratchLen )

/* M-profile ETMv4 exception TYPE names (IHI0064 Exception packet TYPE encoding). */
/* Types 16-23 are IRQ0-7, 24-26 are trace-specific, and 0x208 upwards are IRQ8 onwards. */

{
    if ( exceptionNumber < 16 )
    {
        return TRACEExceptionName( exceptionNumber );
    }

    if ( exceptionNumber < 24 )
    {
        snprintf( scratch, scratchLen, "IRQ%d", exceptionNumber - 16 );
        return scratch;
    }

    if ( exceptionNumber >= 0x208 )
    {
        snprintf( scratch, scratchLen, "IRQ%d", exceptionNumber - 0x200 );
        return scratch;
    }

    switch ( exceptionNumber )
    {
        case 24:
            return "Debug Halt";

        case 25:
            return "Lazy FP Push";

        case 26:
            return "Lockup";

        default:
            return "Reserved";
    }
}
// ====================================================================================================

bool TRACEStateChanged( struct TRACEDecoder *i, enum TRACEchanges c )
{
    bool r = ( i->cpu.changeRecord & ( UINT64_C( 1 ) << c ) ) != 0;
    i->cpu.changeRecord &= ~( UINT64_C( 1 ) << c );
    return r;
}
// ====================================================================================================
void TRACEDecoderForceSync( struct TRACEDecoder *i, bool isSynced )

/* Force the decoder into a specific sync state */

{
    assert( i );
    assert( i->engine );

    if ( isSynced )
    {
        i->stats.syncCount++;
    }
    else
    {
        if ( TRACEDecoderIsSynced( i ) )
        {
            i->stats.lostSyncCount++;
        }
    }

    i->engine->forceSync( i->engine, isSynced );

    if ( i->spec )
    {
        /* Whatever was held belongs to a stream that we are no longer following */
        i->spec->n = 0;
        i->spec->unseen = 0;
    }
}
// ====================================================================================================
void TRACEDecoderSetSpeculation( struct TRACEDecoder *i, uint32_t maxSpecDepth, bool mProfile )

{
    assert( i );

    if ( ( i->protocol != TRACE_PROT_ETM4 ) || ( !maxSpecDepth ) )
    {
        return;
    }

    if ( !i->spec )
    {
        i->spec = ( struct TRACESpeculation * )calloc( 1, sizeof( struct TRACESpeculation ) );
        assert( i->spec );
    }

    i->spec->mProfile = mProfile;
    ETM4DecoderSetSpeculation( i->engine, maxSpecDepth, mProfile );
}
// ====================================================================================================
void TRACEDecoderFlush( struct TRACEDecoder *i, traceDecodeCB cb, void *d )

{
    assert( i );
    assert( cb );

    if ( i->spec && i->spec->n )
    {
        struct TRACECPUState live = i->cpu;

        _specRelease( i, true, cb, d );
        i->spec->unseen = 0;
        i->cpu = live;
        i->cpu.changeRecord = 0;
    }
}
// ====================================================================================================
void TRACEDecoderPump( struct TRACEDecoder *i, uint8_t *buf, int len, traceDecodeCB cb, void *d )

{
    assert( i );
    assert( buf );
    assert( cb );

    /* len can arrive as 0 for the case of an unwrapped buffer */

    if ( i->engine->action )
    {
        while ( len-- )
        {
            if ( i->engine->action(  i->engine, &i->cpu, *( buf++ ) ) )
            {
                /* Something worthy of being reported happened */
                if ( i->spec )
                {
                    _specReport( i, cb, d );
                }
                else
                {
                    cb( d );
                }
            }
        }

    }
    else if ( i->engine->actionPair )
    {
        while ( len > 7 )
        {
            /* MTB processes two words at a time...a from and to address */
            /* (yes, that could be +1 on a uint32_t increment, but I prefer being explicit) */
            if ( i->engine->actionPair( i->engine, &i->cpu, *( uint32_t * )buf, *( uint32_t * )( buf + 4 ) ) )
            {
                /* Something worthy of being reported happened */
                cb( d );
            }

            buf += 8;
            len -= 8;
        }
    }
}
// ====================================================================================================
void TRACEDecoderInit( struct TRACEDecoder *i, enum TRACEprotocol protocol, bool usingAltAddrEncodeSet, genericsReportCB report )

/* Reset a TRACEDecoder instance */

{
    assert( protocol < TRACE_PROT_NUM );

    memset( i, 0, sizeof( struct TRACEDecoder ) );

    TRACEDecoderZeroStats( i );
    i->cpu.addr = ADDRESS_UNKNOWN;
    i->cpu.cycleCount = COUNT_UNKNOWN;
    i->cpu.report = report;
    i->protocol = protocol;

    i->engine = _engine[ protocol ]();

    if ( i->engine->altAddrEncode )
    {
        i->engine->altAddrEncode( i->engine, usingAltAddrEncodeSet );
    }
}

void TRACEDecoderSetETM35Capabilities( struct TRACEDecoder *i, bool mProfile, bool cycleAccurate, uint8_t contextBytes,
                                       bool dataAddress, bool dataValue, bool dataOnly, bool timestampGray )

/* What an ETMv3 trace source is and how it is set up, where the trace does not say. See ETM35DecoderConfigure. */

{
    assert( i );

    if ( i->protocol == TRACE_PROT_ETM35 )
    {
        ETM35DecoderConfigure( i->engine, mProfile, cycleAccurate, contextBytes, dataAddress, dataValue, dataOnly, timestampGray );
    }
}
// ====================================================================================================
void TRACEDecoderSetETM4Capabilities( struct TRACEDecoder *i, uint8_t vmidBytes,
                                      uint8_t timestampBits, bool commitOption,
                                      uint32_t maxSpecDepth, uint32_t p0KeyMax,
                                      uint32_t condKeyMax, uint32_t condSpecialKeys,
                                      bool condPassFail )
{
    assert( i );

    if ( i->protocol == TRACE_PROT_ETM4 )
    {
        ETM4DecoderConfigure( i->engine, vmidBytes, timestampBits, commitOption,
                              maxSpecDepth, p0KeyMax, condKeyMax, condSpecialKeys,
                              condPassFail );
    }
}
// ====================================================================================================

