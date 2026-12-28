/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * TRACE Decoder Module
 * ====================
 *
 */

#ifndef _TRACE_DECODER_
#define _TRACE_DECODER_

#include <stdbool.h>
#include <stdint.h>
#include "generics.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol format */
enum TRACEprotocol
{
    TRACE_PROT_LIST_START = 0,
    TRACE_PROT_ETM35      = TRACE_PROT_LIST_START,
    TRACE_PROT_MTB,
    TRACE_PROT_ETM4,
    TRACE_PROT_LIST_END,
    TRACE_PROT_NUM        = TRACE_PROT_LIST_END,
    TRACE_PROT_NONE       = TRACE_PROT_LIST_END
};

#define TRACEprotocolStrings "ETM3.5", "MTB", "ETM4"


/* Events from the process of pumping bytes through the TRACE decoder */
enum TRACEDecoderPumpEvent
{
    TRACE_EV_NONE,
    TRACE_EV_UNSYNCED,
    TRACE_EV_SYNCED,
    TRACE_EV_ERROR,
    TRACE_EV_MSG_RXED
};

enum TRACEchanges
{
    EV_CH_EX_ENTRY,
    EV_CH_EX_EXIT,
    EV_CH_CLOCKSPEED,
    EV_CH_ENATOMS,
    EV_CH_WATOMS,
    EV_CH_ADDRESS,
    EV_CH_CANCELLED,
    EV_CH_VMID,
    EV_CH_TSTAMP,
    EV_CH_CYCLECOUNT,
    EV_CH_CONTEXTID,
    EV_CH_TRIGGER,
    EV_CH_SECURE,
    EV_CH_ALTISA,
    EV_CH_HYP,
    EV_CH_RESUME,
    EV_CH_REASON,
    EV_CH_JAZELLE,
    EV_CH_THUMB,
    EV_CH_ISLSIP,
    EV_CH_LINEAR,
    EV_CH_TRACESTART,
    EV_CH_TRACESTOP,

    EV_CH_DISCARD,
    EV_CH_OVERFLOW,
    EV_CH_FNRETURN,
    EV_CH_EXRETURN,
    EV_CH_DATASYNC,
    EV_CH_UDATASYNC,
    EV_CH_EVENT0,
    EV_CH_EVENT1,
    EV_CH_EVENT2,
    EV_CH_EVENT3,
    EV_CH_Q,
    EV_CH_CONDITIONAL,
    EV_CH_COMMIT,
    EV_CH_MISPREDICT,
    EV_CH_BRANCH_FUTURE_FLUSH,
    EV_CH_TRACEINFO,                     /* A Trace Info element; specDepth is the depth it gives */
    EV_CH_SPECULATIVE,                   /* This and what follows was never confirmed by the trace source */
    EV_CH_SPECLOST,                      /* Things from before the start of the trace were cancelled; where we are is not known */
    EV_CH_NUM_CHANGES
};

/* Flag for unknown/illegal cycle count */
#define COUNT_UNKNOWN UINT64_MAX
#define ADDRESS_UNKNOWN UINT64_MAX

// ============================================================================
// Messages out of the decoder
// ============================================================================
enum TRACEDecoderMsgType { TRACEDEC_MSG_NONE, TRACE_BRANCH, TRACEDEC_MSG_NUM_MSGS };
enum Mode { TRACE_ADDRMODE_THUMB, TRACE_ADDRMODE_ARM, TRACE_ADDRMODE_JAZELLE };
enum Reason { TRACE_REASON_PERIODIC, TRACE_REASON_TRACEON, TRACE_REASON_TRACEOVF, TRACE_REASON_EXITDBG };

/* TRACE Decoder statistics */
struct TRACEDecoderStats
{
    uint32_t lostSyncCount;              /* Number of times sync has been lost */
    uint32_t syncCount;                  /* Number of times a sync event has been received */
};

struct TRACECPUState
{
    uint64_t changeRecord;               /* Record of what changed since last report */

    // Gross processor state...
    uint64_t ts;                         /* Latest timestamp */
    uint64_t timestampCount;             /* Timestamp element COUNT */
    bool timestampCountUnknown;          /* Timestamp element COUNT is UNKNOWN */
    uint64_t addr;                       /* Latest fully computed address */
    uint64_t toAddr;                     /* Address to run to in linear mode (MTB) */
    uint64_t nextAddr;                   /* Next address to run from in linear mode (MTB) */
    enum Mode addrMode;                  /* What kind of addressing are we using at the moment? */
    uint32_t contextID;                  /* Currently executing context */
    uint32_t vmid;                       /* Current virtual machine ID */
    uint64_t cycleCount;                 /* Cycle Count for exact mode */
    uint16_t exception;                  /* Exception type being executed */
    uint16_t resume;                     /* Interrupt resume code */
    bool serious;                        /* True if there is a serious fault pending */
    uint64_t instCount;                  /* Number of instructions executed */
    uint32_t p0Key;                      /* Right-hand key of the next P0 element */
    uint32_t specDepth;                  /* Current number of speculative P0 elements */
    uint32_t commitCount;                /* Commit elements in the latest packet */
    uint32_t cancelCount;                /* Cancel elements in the latest packet */
    bool mispredict;                     /* Mispredict element present */
    bool branchFutureFlush;              /* Branch Future Flush element present */
    bool speculative;                    /* Element was not committed by the time trace ran out (see EV_CH_SPECULATIVE) */
    uint64_t qCount;                     /* Instructions implied by the latest Q element */
    bool qUnknown;                       /* Q element count is UNKNOWN */
    uint32_t condCCount;                 /* C elements in the latest conditional packet */
    uint32_t condRCount;                 /* R elements in the latest conditional packet */
    uint32_t condResult;                 /* Last conditional result payload */
    uint32_t condCKey;                   /* Last C right-hand key */
    uint32_t condRKey;                   /* Last R left-hand key */
    bool condFlush;                      /* Conditional Flush element present */
    uint8_t exceptionLevel;              /* Current exception level */
    bool am64bit;                        /* Running in 64 bit mode */
    bool amSecure;                       /* Running in secure mode */

    // I-Sync related
    enum Reason reason;                  /* Why this i-sync was generated */
    bool isLSiP;                         /* Flag indicating this is a LSiP startup ISYNC */
    uint8_t numInstructions;             /* Number of dispatched instructions in this call */
    uint8_t watoms;                      /* Number of watoms in this step (exact timing mode only) */
    uint32_t eatoms;                     /* Number of E (executed) atoms in this step */
    uint32_t natoms;                     /* Number of N (non-executed) atoms in this step */
    uint64_t disposition;                /* What happened to condition codes for each instruction? */

    // D-Sync related
    uint8_t dsync_mark;                  /* Co-ordination mark in data flow */
    uint8_t udsync_mark;                 /* Co-ordination mark for unnumbered sync in data flow */

    // State flags
    bool jazelle;                        /* Executing jazelle mode instructions */
    bool nonSecure;                      /* CPU is operating in non-secure mode */
    bool altISA;                         /* CPU is using alt ISA */
    bool hyp;                            /* CPU is in hypervisor mode */
    bool thumb;                          /* CPU is in thumb mode */
    bool clockSpeedChanged;              /* CPU Clockspeed changed since last timestamp */

    // Convinience, for debug reporting
    genericsReportCB report;

    // Debugging
    uint64_t overflows;
};

// ============================================================================
// The TRACE decoder state
// ============================================================================

typedef void ( *traceDecodeCB )( void *d );

struct TRACEDecoder;

struct TRACEDecoderEngine
{
    bool ( *action )        ( struct TRACEDecoderEngine *e, struct TRACECPUState *cpu, uint8_t c  );
    bool ( *actionPair )    ( struct TRACEDecoderEngine *e, struct TRACECPUState *cpu, uint32_t source, uint32_t dest );
    void ( *destroy )       ( struct TRACEDecoderEngine *e );
    bool ( *synced )        ( struct TRACEDecoderEngine *e );
    void ( *forceSync )     ( struct TRACEDecoderEngine *e, bool isSynced );
    const char *( *name )   ( void );

    /* Config specific to ETM3.5 */
    void ( *altAddrEncode ) ( struct TRACEDecoderEngine *e, bool using );
};

struct TRACESpeculation;

struct TRACEDecoder

{
    struct TRACEDecoderStats stats;    /* Record of the statistics */
    struct TRACECPUState cpu;          /* Current state of the CPU */
    struct TRACESpeculation *spec;     /* Elements waiting to be committed or cancelled, if speculation is being resolved */

    enum TRACEprotocol protocol;       /* What trace protocol are we using? */

    struct TRACEDecoderEngine *engine; /* The actual engine for the decode, including internal state */

};

// ====================================================================================================

void TRACEDecoderForceSync( struct TRACEDecoder *i, bool isSynced );
bool TRACEDecoderIsSynced( struct TRACEDecoder *i );

void TRACEDecoderZeroStats( struct TRACEDecoder *i );
struct TRACEDecoderStats *TRACEDecoderGetStats( struct TRACEDecoder *i );

struct TRACECPUState *TRACECPUState( struct TRACEDecoder *i );
bool TRACEStateChanged( struct TRACEDecoder *i, enum TRACEchanges c );

const char *TRACEExceptionName( int exceptionNumber );
const char *TRACEExceptionNameM( int exceptionNumber, char *scratch, size_t scratchLen );
const char *TRACEExceptionNameETM4M( int exceptionNumber, char *scratch, size_t scratchLen );

const char *TRACEDecodeGetProtocolName( enum TRACEprotocol protocol );

void TRACEDecoderPump( struct TRACEDecoder *i, uint8_t *buf, int len, traceDecodeCB cb, void *d );

void TRACEDecoderInit( struct TRACEDecoder *i, enum TRACEprotocol protocol, bool usingAltAddrEncodeSet, genericsReportCB report );
void TRACEDecoderSetETM35Capabilities( struct TRACEDecoder *i, bool mProfile, bool cycleAccurate, uint8_t contextBytes,
                                       bool dataAddress, bool dataValue, bool dataOnly, bool timestampGray );
void TRACEDecoderSetETM4Capabilities( struct TRACEDecoder *i, uint8_t vmidBytes,
                                      uint8_t timestampBits, bool commitOption,
                                      uint32_t maxSpecDepth, uint32_t p0KeyMax,
                                      uint32_t condKeyMax, uint32_t condSpecialKeys,
                                      bool condPassFail );

/* Speculation (ETMv4). With a maximum speculation depth (TRCIDR8.MAXSPEC) of zero, which is the default, everything */
/* is reported as it arrives. Otherwise elements are held until the trace source commits them, those that it cancels */
/* are never reported, and mispredicted atoms are corrected before they are. mProfile is set for ARMv6-M, ARMv7-M   */
/* and ARMv8-M sources, where an Exception Return is something that is committed or cancelled in its own right.     */
void TRACEDecoderSetSpeculation( struct TRACEDecoder *i, uint32_t maxSpecDepth, bool mProfile );

/* Report whatever is still held when there is no more trace. Anything that was never committed is           */
/* reported with EV_CH_SPECULATIVE set on the first such element.                                            */
void TRACEDecoderFlush( struct TRACEDecoder *i, traceDecodeCB cb, void *d );
// ====================================================================================================
#ifdef __cplusplus
}
#endif
#endif
