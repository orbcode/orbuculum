/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * ITM Top for Orbuculum
 * =====================
 *
 */

#include <fcntl.h>
#include <ctype.h>
#include <sys/types.h>
#include <sys/time.h>
#include <signal.h>
#include <sys/stat.h>
#include <stdio.h>
#include <assert.h>
#include <inttypes.h>
#include <getopt.h>

#include "cJSON.h"
#include "generics.h"
#include "uthash.h"
#include "git_version_info.h"
#include "itmDecoder.h"
#include "oflow.h"
#include "symbols.h"
#include "msgSeq.h"
#include "nw.h"
#include "stream.h"

#define CUTOFF              (10)             /* Default cutoff at 0.1% */
#define TOP_UPDATE_INTERVAL (1000)           /* Interval between each on screen update */

#define MAX_EXCEPTIONS      (512)            /* Maximum number of exceptions to be considered */
#define NO_EXCEPTION        (0xFFFFFFFF)     /* Flag indicating no exception is being processed */

#define MSG_REORDER_BUFLEN  (10)             /* Maximum number of samples to re-order for timekeeping */

#define DWT_NUM_EVENTS 6
const char *evName[DWT_NUM_EVENTS] = {"CPI", "Exc", "Slp", "LSU", "Fld", "Cyc"};

struct visitedAddr                           /* Structure for Hashmap of visited/observed addresses */
{
    uint32_t pc;                             /* Sampled address, which is the key for the hash */
    uint64_t visits;                         /* Samples at this address in the current interval */
    struct nameEntry n;                      /* What the address resolved to, kept for as long as the symbols are valid */

    UT_hash_handle hh;
};

struct reportLine

{
    uint64_t count;
    struct nameEntry *n;
};

enum Prot { PROT_OFLOW, PROT_ITM, PROT_UNKNOWN };
const char *protString[] = {"OFLOW", "ITM", NULL};

#define FN_UNKNOWN_STR "Unknown"             /* Name for samples that match no function */
#define OUTFILE_TMP_SUFFIX ".tmp"            /* Added to the name of the live file while it is being written */
#define SYMBOL_CHECK_INTERVAL_US (500000)    /* How often to see if the ELF file has changed under us */
#define EOF_POLL_INTERVAL_US (100000)        /* How often to look for more data in a file that is at its end */

struct exceptionRecord                       /* Record of exception activity */

{
    uint64_t visits;
    int64_t totalTime;
    int64_t minTime;
    int64_t maxTime;
    int64_t maxWallTime;
    uint32_t maxDepth;

    /* Elements used in calcuation */
    bool active;                             /* Are we inside this exception at the moment? */
    int64_t entryTime;
    int64_t thisTime;
    int64_t stealTime;
    uint32_t prev;
};


/* ---------- CONFIGURATION ----------------- */
struct                                       /* Record for options, either defaults or from command line */
{
    uint32_t tag;                            /* Which OFLOW stream are we decoding? */
    bool reportFilenames;                    /* Report filenames for each routine? */
    bool outputExceptions;                   /* Set to include exceptions in output flow */
    bool forceITMSync;                       /* Must ITM start synced? */
    char *file;                              /* File host connection */
    bool endTerminate;                       /* Terminate when the file is exhausted */

    uint32_t hwOutputs;                      /* What hardware outputs are enabled */

    char *deleteMaterial;                    /* Material to delete off filenames for target */

    char *elffile;                           /* Target program config */
    char *odoptions;                         /* Options to pass directly to objdump */

    char *json;                              /* Output in JSON format rather than human readable, either '-' for screen or filename */
    char *outfile;                           /* File to output current information */
    char *logfile;                           /* File to output historic information */
    bool mono;                               /* Supress colour in output */
    int paceDelay;                           /* Delay between blocks of data transmission in file readout */
    uint32_t cutscreen;                      /* Cut screen output after specified number of lines */
    uint32_t maxRoutines;                    /* Historic information to emit */
    bool lineDisaggregation;                 /* Aggregate per line or per function? */
    bool demangle;                           /* Do we want to demangle any C++ we come across? */
    int64_t displayInterval;                 /* What is the display interval? */

    int port;                                /* Source information */
    char *server;
    enum Prot protocol;                      /* What protocol to communicate (default to OFLOW (== orbuculum)) */

} options =
{
    .forceITMSync = true,
    .tag = 1,
    .outfile = NULL,
    .logfile = NULL,
    .lineDisaggregation = false,
    .maxRoutines = 8,
    .demangle = true,
    .displayInterval = TOP_UPDATE_INTERVAL * 1000,
    .port = OFCLIENT_SERVER_PORT,
    .server = "localhost"
};

/* ----------- LIVE STATE ----------------- */
struct
{
    struct ITMDecoder i;                               /* The decoders and the packets from them */
    struct MSGSeq    d;                                   /* Message (re-)sequencer */
    struct ITMPacket h;
    struct OFLOW c;
    enum timeDelay timeStatus;                         /* Indicator of if this time is exact */
    uint64_t timeStamp;                                /* Latest received time */
    struct Frame cobsPart;                             /* Any part frame that has been received */

    struct SymbolSet *s;                               /* Symbols read from elf */
    struct nameEntry *n;                               /* Current table of recognised names */

    struct visitedAddr *addresses;                     /* Addresses we received in the SWV */

    struct exceptionRecord er[MAX_EXCEPTIONS];         /* Exceptions we received on this interval */
    uint32_t currentException;                         /* Exception we are currently embedded in */
    uint32_t erDepth;                                  /* Current depth of exception stack */
    char *depthList;                                   /* Record of maximum depth of exceptions */

    int64_t lastReportus;                              /* Last time an output report was generated, in microseconds */
    int64_t lastReportTicks;                           /* Last time an output report was generated, in ticks */
    uint32_t ITMoverflows;                             /* Has an ITM overflow been detected? */
    uint32_t SWPkt;                                    /* Number of SW Packets received */
    uint32_t TSPkt;                                    /* Number of TS Packets received */
    uint32_t HWPkt;                                    /* Number of HW Packets received */
    uint32_t dwt_event_acc[DWT_NUM_EVENTS];            /* Accumulator for DWT events */

    FILE *jsonfile;                                    /* File where json output is being dumped */
    uint32_t interrupts;
    uint32_t sleeps;
    uint32_t notFound;
    volatile sig_atomic_t ending;                      /* Flag to exit, which is set from the signal handler */
    char *outfileTmp;                                  /* Name the live file is written under before it is moved into place */

} _r;

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Internally available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
int64_t _timestamp( void )

{
    struct timeval te;
    gettimeofday( &te, NULL ); // get current time
    int64_t microseconds = te.tv_sec * 1000000LL + ( te.tv_usec ); // accumulate microseconds
    return microseconds;
}
// ====================================================================================================
int _addresses_sort_fn( void *a, void *b )

{
    if ( ( ( ( struct visitedAddr * )a )->n.addr ) < ( ( ( struct visitedAddr * )b )->n.addr ) )
    {
        return -1;
    }

    if ( ( ( ( struct visitedAddr * )a )->n.addr ) > ( ( ( struct visitedAddr * )b )->n.addr ) )
    {
        return 1;
    }

    return 0;
}
// ====================================================================================================
static int _cmpU32( uint32_t a, uint32_t b )

/* Three-way compare. Subtraction is not used for this, as the result does not fit in an int */

{
    return ( a > b ) - ( a < b );
}
// ====================================================================================================
int _routines_sort_fn( void *a, void *b )

/* Put addresses into the order that the report is merged in, so the tests here have to match those in the merge */

{
    const struct nameEntry *na = &( ( struct visitedAddr * )a )->n;
    const struct nameEntry *nb = &( ( struct visitedAddr * )b )->n;
    int r;

    if ( options.reportFilenames )
    {
        r = _cmpU32( na->fileindex, nb->fileindex );

        if ( r )
        {
            return r;
        }
    }

    r = _cmpU32( na->functionindex, nb->functionindex );

    if ( r )
    {
        return r;
    }

    return _cmpU32( na->line, nb->line );
}
// ====================================================================================================
static const char *_functionName( uint32_t functionindex )

/* Name for a function index, including the case where the sample matched nothing */

{
    return ( functionindex == NO_FUNCTION ) ? FN_UNKNOWN_STR : SymbolFunction( _r.s, functionindex );
}
// ====================================================================================================
static bool _jsonToScreen( void )

/* Is the JSON output going to the screen, in which case nothing else may be written to it? */

{
    return ( options.json ) && ( !strcmp( options.json, "-" ) );
}
// ====================================================================================================
int _report_sort_fn( const void *a, const void *b )

{
    const uint64_t ca = ( ( const struct reportLine * )a )->count;
    const uint64_t cb = ( ( const struct reportLine * )b )->count;

    /* Largest count first */
    return ( cb > ca ) - ( cb < ca );
}
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Handler for individual message types from SWO
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
void _exitEx( int64_t ts )

{
    if ( _r.currentException == NO_EXCEPTION )
    {
        /* This can happen under startup and overflow conditions */
        return;
    }

    /* Calculate total time for this exception as we're leaving it */
    int64_t thisTime = ts - _r.er[_r.currentException].entryTime;
    int64_t thisStealTime = _r.er[_r.currentException].stealTime;

    _r.er[_r.currentException].thisTime += thisTime;
    _r.er[_r.currentException].visits++;
    _r.er[_r.currentException].totalTime += _r.er[_r.currentException].thisTime;

    /* This exception is not live any more. A flag is used for that as an entryTime of zero is a legal time */
    _r.er[_r.currentException].active = false;
    _r.er[_r.currentException].entryTime = 0;

    /* ...and account for this time */
    if ( ( !_r.er[_r.currentException].minTime ) || ( _r.er[_r.currentException].thisTime < _r.er[_r.currentException].minTime ) )
    {
        _r.er[_r.currentException].minTime = _r.er[_r.currentException].thisTime;
    }

    if ( _r.er[_r.currentException].thisTime > _r.er[_r.currentException].maxTime )
    {
        _r.er[_r.currentException].maxTime = _r.er[_r.currentException].thisTime;
    }

    const int64_t walltime = _r.er[_r.currentException].thisTime + _r.er[_r.currentException].stealTime;

    if ( walltime > _r.er[_r.currentException].maxWallTime )
    {
        _r.er[_r.currentException].maxWallTime = walltime;
    }

    if ( _r.erDepth > _r.er[_r.currentException].maxDepth )
    {
        _r.er[_r.currentException].maxDepth = _r.erDepth;
    }

    /* Step out of this exception */
    _r.currentException = _r.er[_r.currentException].prev;

    if ( _r.erDepth )
    {
        _r.erDepth--;
    }

    /* If we are still in an exception then carry on accounting */
    if ( _r.currentException != NO_EXCEPTION )
    {
        _r.er[_r.currentException].entryTime = ts;
        _r.er[_r.currentException].stealTime += thisTime + thisStealTime;
    }
}
// ====================================================================================================
void _handleTS( struct TSMsg *m, struct ITMDecoder *i )

{
    assert( m->msgtype == MSG_TS );

    _r.timeStatus = m->timeStatus;
    _r.timeStamp += m->timeInc;
}
// ====================================================================================================
void _handleException( struct excMsg *m, struct ITMDecoder *i )

{
    assert( m->msgtype == MSG_EXCEPTION );
    assert( m->exceptionNumber < MAX_EXCEPTIONS );

    switch ( m->eventType )
    {
        case EXEVENT_ENTER:
            if ( _r.er[m->exceptionNumber].active )
            {
                /* We beleive we are already in this exception. This can happen when we've lost
                 * messages due to ITM overflow. Don't process the enter. Everything will get
                 * fixed up in the next EXEXIT_RESUME which will reset everything.
                 */
                break;
            }

            if ( _r.currentException != NO_EXCEPTION )
            {
                /* Already in an exception ... account for time until now */
                _r.er[_r.currentException].thisTime += _r.timeStamp - _r.er[_r.currentException].entryTime;
            }

            /* Record however we got to this exception */
            _r.er[m->exceptionNumber].prev = _r.currentException;

            /* Now dip into this exception */
            _r.currentException = m->exceptionNumber;
            _r.er[m->exceptionNumber].active = true;
            _r.er[m->exceptionNumber].entryTime = _r.timeStamp;
            _r.er[m->exceptionNumber].thisTime = 0;
            _r.er[m->exceptionNumber].stealTime = 0;
            _r.erDepth++;
            break;

        case EXEVENT_RESUME: /* Unwind all levels of exception (deals with tail chaining) */
            while ( ( _r.currentException != m->exceptionNumber ) && ( _r.erDepth ) )
            {
                _exitEx( _r.timeStamp );
            }

            break;

        case EXEVENT_EXIT: /* Exit single level of exception */
            _exitEx( _r.timeStamp );
            break;

        default:
        case EXEVENT_UNKNOWN:
            genericsReport( V_INFO, "Unrecognised exception event (%d,%d)" EOL, m->eventType, m->exceptionNumber );
            break;
    };
}
// ====================================================================================================
// ====================================================================================================
void _handleDWTEvent( struct dwtMsg *m, struct ITMPacket *p )

{
    for ( uint32_t i = 0; i < DWT_NUM_EVENTS; i++ )
    {
        if ( m->event & ( 1 << i ) )
        {
            _r.dwt_event_acc[i]++;
        }
    }
}
// ====================================================================================================
void _handleSW( struct ITMDecoder *i, struct ITMPacket *p )

{

}
// ====================================================================================================
// ====================================================================================================
// Outputter routines
// ====================================================================================================
// ====================================================================================================
uint32_t _consolodateReport( struct reportLine **returnReport, uint32_t *returnReportLines )

{
    /* Sleeping is not an address, so it stays out of the hash where a sampled pc could collide with it */
    static struct nameEntry sleepEntry = { .fileindex = NO_FILE, .functionindex = FN_SLEEPING, .addr = FN_SLEEPING };
    struct visitedAddr *a;

    uint32_t reportLines = 0;
    uint32_t total = 0;

    /* There cannot be more lines than there are addresses, plus one for sleeping */
    struct reportLine *report = ( struct reportLine * )malloc( sizeof( struct reportLine ) * ( HASH_COUNT( _r.addresses ) + 1 ) );

    if ( !report )
    {
        genericsExit( -1, "Out of memory" EOL );
    }


    /* Put the address into order of the file and function names */
    HASH_SORT( _r.addresses, _routines_sort_fn );

    /* Now merge them together. The hash is kept from one interval to the next so that an address is only */
    /* ever resolved once, which means that it also holds addresses that were not seen this time around.  */
    for ( a = _r.addresses; a != NULL; a = a->hh.next )
    {
        if ( !a->visits )
        {
            continue;
        }

        if ( ( reportLines == 0 ) ||
                ( ( options.reportFilenames ) &&  ( report[reportLines - 1].n->fileindex != a->n.fileindex ) ) ||
                ( report[reportLines - 1].n->functionindex != a->n.functionindex ) ||
                ( ( report[reportLines - 1].n->line != a->n.line ) && ( options.lineDisaggregation ) ) )
        {
            /* Start a new report line */
            reportLines++;
            report[reportLines - 1].n = &a->n;
            report[reportLines - 1].count = 0;
        }

        report[reportLines - 1].count += a->visits;
        total += a->visits;
        a->visits = 0;
    }


    /* Now fold in any sleeping entries */
    report[reportLines].n = &sleepEntry;
    report[reportLines].count = _r.sleeps;
    reportLines++;
    total += _r.sleeps;
    _r.sleeps = 0;

    /* Now put the whole thing into order of number of samples */
    qsort( report, reportLines, sizeof( struct reportLine ), _report_sort_fn );

    *returnReport = report;
    *returnReportLines = reportLines;


    return total;
}
// ====================================================================================================
static void _outputJson( FILE *f, uint32_t total, uint32_t reportLines, struct reportLine *report, int64_t timeStamp )

/* Produce the output to JSON */

{
    /* JSON output constructor */
    cJSON *jsonStore;
    cJSON *jsonElement;
    cJSON *jsonTopTable;
    cJSON *jsonStatsTable;
    cJSON *jsonTableEntry;
    cJSON *jsonIntTable;
    char *opString;

    /* Start of frame  ====================================================== */
    jsonStore = cJSON_CreateObject();
    assert( jsonStore );
    jsonElement = cJSON_CreateNumber( timeStamp );
    assert( jsonElement );
    cJSON_AddItemToObject( jsonStore, "timestamp", jsonElement );
    jsonElement = cJSON_CreateNumber( total );
    assert( jsonElement );
    cJSON_AddItemToObject( jsonStore, "elements", jsonElement );
    jsonElement = cJSON_CreateNumber( timeStamp - _r.lastReportus );
    assert( jsonElement );
    cJSON_AddItemToObject( jsonStore, "interval", jsonElement );

    /* Create stats ========================================================= */
    jsonStatsTable = cJSON_CreateObject();
    assert( jsonStatsTable );
    cJSON_AddItemToObject( jsonStore, "stats", jsonStatsTable );

    jsonElement = cJSON_CreateNumber( ITMDecoderGetStats( &_r.i )->overflow );
    assert( jsonElement );
    cJSON_AddItemToObject( jsonStatsTable, "overflow", jsonElement );

    jsonElement = cJSON_CreateNumber( ITMDecoderGetStats( &_r.i )->syncCount );
    assert( jsonElement );
    cJSON_AddItemToObject( jsonStatsTable, "itmsync", jsonElement );
    jsonElement = cJSON_CreateNumber( ITMDecoderGetStats( &_r.i )->ErrorPkt );
    assert( jsonElement );
    cJSON_AddItemToObject( jsonStatsTable, "error", jsonElement );


    /* Create top table ====================================================== */
    jsonTopTable = cJSON_CreateArray();
    assert( jsonTopTable );
    cJSON_AddItemToObject( jsonStore, "toptable", jsonTopTable );

    for ( uint32_t n = 0; n < reportLines; n++ )
    {
        if ( report[n].count )
        {
            char *d = NULL;

            /* Output in JSON Format */
            jsonTableEntry = cJSON_CreateObject();
            assert( jsonTableEntry );

            jsonElement = cJSON_CreateNumber( report[n].count );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "count", jsonElement );
            jsonElement = cJSON_CreateString( SymbolFilename( _r.s, report[n].n->fileindex ) );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "filename", jsonElement );

            jsonElement = cJSON_CreateString(  d ? d : _functionName( report[n].n->functionindex ) );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "function", jsonElement );

            if ( options.lineDisaggregation )
            {
                jsonElement = cJSON_CreateNumber( report[n].n->line ? report[n].n->line : 0 );
                assert( jsonElement );
                cJSON_AddItemToObject( jsonTableEntry, "line", jsonElement );
            }

            cJSON_AddItemToObject( jsonTopTable, "top", jsonTableEntry );
        }
    }

    /* Now add the interrupt metrics ================================================ */
    jsonIntTable = cJSON_CreateArray();
    assert( jsonIntTable );
    cJSON_AddItemToObject( jsonStore, "exceptions", jsonIntTable );

    for ( uint32_t e = 0; e < MAX_EXCEPTIONS; e++ )
    {
        if ( _r.er[e].visits )
        {
            jsonTableEntry = cJSON_CreateObject();
            assert( jsonTableEntry );
            cJSON_AddItemToObject( jsonIntTable, "exceptions", jsonTableEntry );
            jsonElement = cJSON_CreateNumber( e );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "ex", jsonElement );
            jsonElement = cJSON_CreateNumber( _r.er[e].visits );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "count", jsonElement );
            jsonElement = cJSON_CreateNumber( _r.er[e].maxDepth );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "maxd", jsonElement );
            jsonElement = cJSON_CreateNumber( _r.er[e].totalTime );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "totalt", jsonElement );
            jsonElement = cJSON_CreateNumber( _r.er[e].minTime );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "mint", jsonElement );
            jsonElement = cJSON_CreateNumber( _r.er[e].maxTime );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "maxt", jsonElement );
            jsonElement = cJSON_CreateNumber( _r.er[e].maxWallTime );
            assert( jsonElement );
            cJSON_AddItemToObject( jsonTableEntry, "maxwt", jsonElement );
        }
    }

    /* Close off JSON report - if you want your printing pretty then use the first line */
    //opString=cJSON_Print(jsonStore);

    opString = cJSON_PrintUnformatted( jsonStore );
    cJSON_Delete( jsonStore );
    fprintf( f, "%s" EOL, opString );

    /* Something is probably reading this as it is written, so do not leave the record in a buffer */
    fflush( f );
    free( opString );
}

static const char *ExceptionNames[] =
{
    [0] = "None",
    [1] = "Reset",
    [2] = "NMI",
    [3] = "HardFault",
    [4] = "MemManage",
    [5] = "BusFault",
    [6] = "UsageFault",
    [7] = "Reserved",
    [8] = "Reserved",
    [9] = "Reserved",
    [10] = "Reserved",
    [11] = "SVCall",
    [12] = "DebugMonitor",
    [13] = "Reserved",
    [14] = "PendSV",
    [15] = "SysTick",
};

// ====================================================================================================
static void _writeRecord( FILE *f, const char *name, bool withLine, uint32_t line, uint32_t percentage )

/* Write one record to a live or historic file. The name is quoted if it would otherwise break the CSV, which */
/* demangled C++ names do as they can hold commas.                                                           */

{
    const bool quote = ( strpbrk( name, ",\"\r\n" ) != NULL );

    if ( quote )
    {
        fputc( '"', f );
    }

    for ( const char *c = name; *c; c++ )
    {
        if ( *c == '"' )
        {
            fputc( '"', f );
        }

        fputc( *c, f );
    }

    if ( withLine )
    {
        fprintf( f, "::%" PRIu32, line );
    }

    if ( quote )
    {
        fputc( '"', f );
    }

    fprintf( f, ",%3" PRIu32 ".%02" PRIu32 EOL, percentage / 100, percentage % 100 );
}
// ====================================================================================================
static void _outputTop( uint32_t total, uint32_t reportLines, struct reportLine *report, int64_t lastTime )

/* Produce the output */

{
    uint64_t samples = 0;
    uint64_t dispSamples = 0;
    uint32_t percentage;
    uint32_t totPercent = 0;

    FILE *p = NULL;
    FILE *q = NULL;
    uint32_t printed = 0;

    /* This is the file retaining the current samples. It is written under another name and moved into */
    /* place when it is complete, so that whatever reads it never sees it empty or part written.       */
    if ( options.outfile )
    {
        p = fopen( _r.outfileTmp, "w" );
    }

    /* This is the file containing the historic samples */
    if ( options.logfile )
    {
        q = fopen( options.logfile, "a" );
    }

    genericsFPrintf( stdout, CLEAR_SCREEN );

    if ( total )
    {
        for ( uint32_t n = 0; n < reportLines; n++ )
        {
            percentage = ( report[n].count * 10000 ) / total;
            samples += report[n].count;

            if ( report[n].count )
            {
                char *d = NULL;

                if ( ( percentage >= CUTOFF ) && ( ( !options.cutscreen ) || ( n < options.cutscreen ) ) )
                {
                    dispSamples += report[n].count;
                    totPercent += percentage;

                    genericsFPrintf( stdout, C_DATA "%3d.%02d%% " C_SUPPORT " %7" PRIu64 " ", percentage / 100, percentage % 100, report[n].count );


                    if ( ( options.reportFilenames ) && ( report[n].n->fileindex != NO_FILE ) )
                    {
                        genericsFPrintf( stdout, C_CONTEXT "%s" C_RESET "::", SymbolFilename( _r.s, report[n].n->fileindex ) );
                    }

                    if ( ( options.lineDisaggregation ) && ( report[n].n->line ) )
                    {
                        genericsFPrintf( stdout, C_SUPPORT2 "%s" C_RESET "::" C_CONTEXT "%d" EOL, d ? d : _functionName( report[n].n->functionindex ), report[n].n->line );
                    }
                    else
                    {
                        genericsFPrintf( stdout, C_SUPPORT2 "%s" C_RESET EOL, d ? d : _functionName( report[n].n->functionindex ) );
                    }

                    printed++;
                }

                /* Write to current and historical data files if appropriate */
                if ( percentage >= CUTOFF )
                {
                    const char *name = d ? d : _functionName( report[n].n->functionindex );

                    if ( ( p ) && ( n < options.maxRoutines ) )
                    {
                        _writeRecord( p, name, options.lineDisaggregation, report[n].n->line, percentage );
                    }

                    if ( q )
                    {
                        _writeRecord( q, name, options.lineDisaggregation, report[n].n->line, percentage );
                    }

                }
            }
        }
    }

    genericsFPrintf( stdout, C_RESET "-----------------" EOL );

    genericsFPrintf( stdout, C_DATA "%3d.%02d%% " C_SUPPORT " %7" PRIu64 " " C_RESET "of "C_DATA" %" PRIu64 " "C_RESET" Samples" EOL, totPercent / 100, totPercent % 100, dispSamples, samples );

    if ( p )
    {
        fclose( p );
#ifdef WIN32
        /* Windows will not rename over the top of a file that is already there */
        remove( options.outfile );
#endif

        if ( rename( _r.outfileTmp, options.outfile ) )
        {
            genericsReport( V_WARN, "Could not update %s" EOL, options.outfile );
        }
    }

    if ( q )
    {
        fprintf( q, "===================================" EOL );
        fclose( q );
    }

    bool havePrinted = false;

    /* DWT Event counters */
    for ( uint32_t i = 0; i < DWT_NUM_EVENTS; i++ )
    {
        if ( _r.dwt_event_acc[i] )
        {
            havePrinted = true;
            genericsFPrintf( stdout, "%4s:" C_DATA "%7d " C_RESET, evName[i], _r.dwt_event_acc[i] );
        }
    }

    if ( havePrinted )
    {
        genericsFPrintf( stdout, EOL );
    }

    if ( options.outputExceptions )
    {
        /* Tidy up screen output */
        while ( printed++ <= options.cutscreen )
        {
            genericsFPrintf( stdout, EOL );
        }

        genericsFPrintf( stdout, EOL " Exception         |   Count  |  MaxD | TotalTicks  |   %%   |  AveTicks  |  minTicks  |  maxTicks  |  maxWall " EOL );
        genericsFPrintf( stdout, /**/"-------------------+----------+-------+-------------+-------+------------+------------+------------+----------" EOL );

        for ( uint32_t e = 0; e < MAX_EXCEPTIONS; e++ )
        {

            if ( _r.er[e].visits )
            {
                char exceptionName[30] = { 0 };

                if ( e < 16 )
                {
                    snprintf( exceptionName, sizeof( exceptionName ), "(%s)", ExceptionNames[e] );
                }
                else
                {
                    snprintf( exceptionName, sizeof( exceptionName ), "(IRQ %d)", e - 16 );
                }

                /* Without timestamps from the target there are no ticks to take a percentage of */
                const uint64_t intervalTicks = _r.timeStamp - _r.lastReportTicks;
                const float util_percent = intervalTicks ? ( ( float )_r.er[e].totalTime / intervalTicks * 100.0f ) : 0.0f;
                genericsFPrintf( stdout, C_DATA "%3" PRIu32 " %-14s" C_RESET " | " C_DATA "%8" PRIu64 C_RESET " |" C_DATA " %5"
                                 PRIu32 C_RESET " | "C_DATA " %9" PRId64 C_RESET "  |" C_DATA "%6.1f" C_RESET " |  " C_DATA "%9" PRIu64 C_RESET " | " C_DATA "%9" PRId64 C_RESET "  | " C_DATA" %9" PRId64 C_RESET " | " C_DATA "%9"
                                 PRId64 C_RESET EOL,
                                 e, exceptionName, _r.er[e].visits, _r.er[e].maxDepth, _r.er[e].totalTime, util_percent, _r.er[e].totalTime / _r.er[e].visits, _r.er[e].minTime, _r.er[e].maxTime, _r.er[e].maxWallTime );
            }
        }

        if ( _r.timeStamp == ( uint64_t )_r.lastReportTicks )
        {
            genericsFPrintf( stdout, EOL "No timestamps received, so there are no tick measurements. Enable timestamps on the target." EOL );
        }
    }

    genericsFPrintf( stdout, EOL C_RESET "[%s%s%s%s" C_RESET "] ",
                     ( _r.ITMoverflows != ITMDecoderGetStats( &_r.i )->overflow ) ? C_OVF_IND "V" : C_RESET "-",
                     ( _r.SWPkt != ITMDecoderGetStats( &_r.i )->SWPkt ) ? C_SOFT_IND "S" : C_RESET "-",
                     ( _r.TSPkt != ITMDecoderGetStats( &_r.i )->TSPkt ) ? C_TSTAMP_IND "T" : C_RESET "-",
                     ( _r.HWPkt != ITMDecoderGetStats( &_r.i )->HWPkt ) ? C_HW_IND "H" : C_RESET "-" );

    if ( ( _r.lastReportTicks ) && ( lastTime != _r.lastReportus ) )
        genericsFPrintf( stdout, "Interval = " C_DATA "%" PRId64 "ms " C_RESET "/ "C_DATA "%" PRIu64 C_RESET " (~" C_DATA "%" PRIu64 C_RESET " Ticks/ms)" EOL,
                         ( ( lastTime - _r.lastReportus ) ) / 1000, _r.timeStamp - _r.lastReportTicks, ( ( _r.timeStamp - _r.lastReportTicks ) * 1000 ) / ( lastTime - _r.lastReportus ) );
    else
    {
        genericsFPrintf( stdout, C_RESET "Interval = " C_DATA "%" PRId64 C_RESET "ms" EOL, ( ( lastTime - _r.lastReportus ) ) / 1000 );
    }

    genericsReport( V_INFO, "         Ovf=%3d  ITMSync=%3d ITMErrors=%3d" EOL,
                    ITMDecoderGetStats( &_r.i )->overflow,
                    ITMDecoderGetStats( &_r.i )->syncCount,
                    ITMDecoderGetStats( &_r.i )->ErrorPkt );

}

// ====================================================================================================
void _handlePCSample( struct pcSampleMsg *m, struct ITMDecoder *i )

{
    assert( m->msgtype == MSG_PC_SAMPLE );

    struct visitedAddr *a;

    if ( m->sleep )
    {
        /* This is a sleep packet */
        _r.sleeps++;
    }
    else
    {
        HASH_FIND_INT( _r.addresses, &m->pc, a );

        if ( a )
        {
            a->visits++;
        }
        else
        {
            /* This is a new entry - record it against the sampled pc, which is what it is looked up by */
            a = ( struct visitedAddr * )calloc( 1, sizeof( struct visitedAddr ) );
            MEMCHECKV( a );
            a->visits = 1;
            a->pc = m->pc;

            /* Find a matching name record if there is one */
            if ( !SymbolLookup( _r.s, m->pc, &a->n ) )
            {
                /* Nothing matches, so do not let this be credited to whatever is at index 0 */
                a->n.fileindex = NO_FILE;
                a->n.functionindex = NO_FUNCTION;
                a->n.line = 0;
            }

            HASH_ADD_INT( _r.addresses, pc, a );
        }
    }
}
// ====================================================================================================
void _flushHash( void )

{
    struct visitedAddr *a, *tmp;

    HASH_ITER( hh, _r.addresses, a, tmp )
    {
        HASH_DEL( _r.addresses, a );
        free( a );
    }
}
// ====================================================================================================
// Pump characters into the itm decoder
// ====================================================================================================
void _itmPumpProcess( uint8_t c )

{
    typedef void ( *handlers )( void *decoded, struct ITMDecoder * i );

    /* Handlers for each complete message received */
    static const handlers h[MSG_NUM_MSGS] =
    {
        /* MSG_UNKNOWN */         NULL,
        /* MSG_RESERVED */        NULL,
        /* MSG_ERROR */           NULL,
        /* MSG_NONE */            NULL,
        /* MSG_SOFTWARE */        NULL,
        /* MSG_NISYNC */          NULL,
        /* MSG_OSW */             NULL,
        /* MSG_DATA_ACCESS_WP */  NULL,
        /* MSG_DATA_RWWP */       NULL,
        /* MSG_PC_SAMPLE */       ( handlers )_handlePCSample,
        /* MSG_DWT_EVENT */       ( handlers )_handleDWTEvent,
        /* MSG_EXCEPTION */       ( handlers )_handleException,
        /* MSG_TS */              ( handlers )_handleTS
    };

    struct msg *p;

    if ( !MSGSeqPump( &_r.d, c ) )
    {
        return;
    }

    /* We are synced timewise, so empty anything that has been waiting */
    while ( true )
    {
        p = MSGSeqGetPacket( &_r.d );

        if ( !p )
        {
            /* all read */
            break;
        }

        assert( p->genericMsg.msgtype < MSG_NUM_MSGS );

        if ( h[p->genericMsg.msgtype] )
        {
            ( h[p->genericMsg.msgtype] )( p, &_r.i );
        }
    }

    return;
}
// ====================================================================================================
// ====================================================================================================
// Protocol pump for decoding messages
// ====================================================================================================
// ====================================================================================================
void _printHelp( const char *const progName )

{
    genericsFPrintf( stderr, "Usage: %s [options]" EOL, progName );
    genericsFPrintf( stderr, "    -c, --cut-after:    <num> Cut screen output after number of lines" EOL );
    genericsFPrintf( stderr, "    -D, --no-demangle:  Switch off C++ symbol demangling" EOL );
    genericsFPrintf( stderr, "    -d, --del-prefix:   <DeleteMaterial> to take off front of filenames" EOL );
    genericsFPrintf( stderr, "    -e, --elf-file:     <ElfFile> to use for symbols" EOL );
    genericsFPrintf( stderr, "    -E, --exceptions:   Include exceptions in output report" EOL );
    genericsFPrintf( stderr, "    -f, --input-file:   <filename> Take input from specified file" EOL );
    genericsFPrintf( stderr, "    -g, --record-file:  <LogFile> append historic records to specified file" EOL );
    genericsFPrintf( stderr, "    -h, --help:         This help" EOL );
    genericsFPrintf( stderr, "    -I, --interval:     <interval> Display interval in milliseconds (defaults to %dms)" EOL, TOP_UPDATE_INTERVAL );
    genericsFPrintf( stderr, "    -j, --json-file:    <filename> Output to file in JSON format (or screen if <filename> is '-')" EOL );
    genericsFPrintf( stderr, "    -l, --agg-lines:    Aggregate per line rather than per function" EOL );
    genericsFPrintf( stderr, "    -M, --no-colour:    Supress colour in output" EOL );
    genericsFPrintf( stderr, "    -n, --itm-sync:     Enforce sync requirement for ITM (i.e. ITM needs to issue syncs)" EOL );
    genericsFPrintf( stderr, "    -o, --output-file:  <filename> to be used for output live file" EOL );
    genericsFPrintf( stderr, "    -O, --objdump-opts: <options> Options to pass directly to objdump" EOL );
    genericsFPrintf( stderr, "    -p, --protocol:     { OFLOW ITM } Protocol to communicate, default is OFLOW. Must be given if -s is" EOL );
    genericsFPrintf( stderr, "    -P, --pace:         <microseconds> delay in block of data transmission to clients" EOL );
    genericsFPrintf( stderr, "    -r, --routines:     <routines> to record in live file (default %d routines)" EOL, options.maxRoutines );
    genericsFPrintf( stderr, "    -R, --report-files: Report filenames as part of function discriminator" EOL );
    genericsFPrintf( stderr, "    -s, --server:       <Server>:<Port> to use" EOL );
    genericsFPrintf( stderr, "    -t, --tag:          <stream> Which OFLOW tag to use (normally 1)" EOL );
    genericsFPrintf( stderr, "    -v, --verbose:      <level> Verbose mode 0(errors)..3(debug)" EOL );
    genericsFPrintf( stderr, "    -V, --version:      Print version and exit" EOL );
    genericsFPrintf( stderr, "    -x, --eof:          When reading from file, report and terminate at end of file" EOL );
    genericsFPrintf( stderr, EOL "Environment Variables;" EOL );
    genericsFPrintf( stderr, "  OBJDUMP: to use non-standard obbdump binary" EOL );
}
// ====================================================================================================
void _printVersion( void )

{
    genericsFPrintf( stderr, "orbtop version " GIT_DESCRIBE EOL );
}
// ====================================================================================================
static struct option _longOptions[] =
{
    {"cut-after", required_argument, NULL, 'c'},
    {"no-demangle", no_argument, NULL, 'D'},
    {"del-prefix", required_argument, NULL, 'd'},
    {"elf-file", required_argument, NULL, 'e'},
    {"exceptions", no_argument, NULL, 'E'},
    {"input-file", required_argument, NULL, 'f'},
    {"record-file", required_argument, NULL, 'g'},
    {"help", no_argument, NULL, 'h'},
    {"interval", required_argument, NULL, 'I'},
    {"json-file", required_argument, NULL, 'j'},
    {"agg-lines", no_argument, NULL, 'l'},
    {"itm-sync", no_argument, NULL, 'n'},
    {"no-colour", no_argument, NULL, 'M'},
    {"no-color", no_argument, NULL, 'M'},
    {"output-file", required_argument, NULL, 'o'},
    {"objdump-opts", required_argument, NULL, 'O'},
    {"protocol", required_argument, NULL, 'p'},
    {"pace", required_argument, NULL, 'P'},
    {"routines", required_argument, NULL, 'r'},
    {"report-files", no_argument, NULL, 'R'},
    {"server", required_argument, NULL, 's'},
    {"tag", required_argument, NULL, 't'},
    {"verbose", required_argument, NULL, 'v'},
    {"version", no_argument, NULL, 'V'},
    {"eof", no_argument, NULL, 'x'},
    {NULL, no_argument, NULL, 0}
};
// ====================================================================================================
static bool _parseNumber( const char *str, long min, long max, long *result )

/* Get a whole number in a range from an option argument, with no trailing junk */

{
    char *end;

    errno = 0;
    long v = strtol( str, &end, 0 );

    if ( ( end == str ) || ( *end ) || ( errno ) || ( v < min ) || ( v > max ) )
    {
        return false;
    }

    *result = v;
    return true;
}
// ====================================================================================================
errcode _processOptions( int argc, char *argv[] )

{
    int c, optionIndex = 0;
    bool protExplicit = false;
    bool serverExplicit = false;
    bool portExplicit = false;
    long num;

    while ( ( c = getopt_long ( argc, argv, "c:d:DEe:f:g:hVI:j:lMnO:o:p:P:r:Rs:t:v:x", _longOptions, &optionIndex ) ) != -1 )
        switch ( c )
        {
            // ------------------------------------
            case 'c':
                if ( !_parseNumber( optarg, 0, INT32_MAX, &num ) )
                {
                    genericsReport( V_ERROR, "Number of lines to cut after is out of range" EOL );
                    return ERR;
                }

                options.cutscreen = num;
                break;

            // ------------------------------------
            case 'e':
                options.elffile = optarg;
                break;

            // ------------------------------------
            case 'E':
                options.outputExceptions = true;
                break;

            // ------------------------------------
            case 'f':
                options.file = optarg;
                break;

            // ------------------------------------
            case 'g':
                options.logfile = optarg;
                break;

            // ------------------------------------
            case 'd':
                options.deleteMaterial = optarg;
                break;

            // ------------------------------------
            case 'D':
                options.demangle = false;
                break;

            // ------------------------------------
            case 'I':
                options.displayInterval = ( int64_t ) ( atof( optarg ) * 1000 );

                if ( options.displayInterval <= 0 )
                {
                    genericsReport( V_ERROR, "Display interval is out of range" EOL );
                    return ERR;
                }

                break;

            // ------------------------------------
            case 'j':
                options.json = optarg;
                break;

            // ------------------------------------
            case 'l':
                options.lineDisaggregation = true;
                break;

            // ------------------------------------
            case 'r':
                if ( !_parseNumber( optarg, 1, INT32_MAX, &num ) )
                {
                    genericsReport( V_ERROR, "Number of routines is out of range" EOL );
                    return ERR;
                }

                options.maxRoutines = num;
                break;

            // ------------------------------------

            case 'M':
                options.mono = true;
                break;

            // ------------------------------------

            case 'n':
                options.forceITMSync = false;
                break;

            // ------------------------------------
            case 'o':
                options.outfile = optarg;
                break;

            // ------------------------------------

            case 'p':
                options.protocol = PROT_UNKNOWN;
                protExplicit = true;

                for ( int i = 0; protString[i]; i++ )
                {
                    if ( !strcmp( protString[i], optarg ) )
                    {
                        options.protocol = i;
                        break;
                    }
                }

                if ( options.protocol == PROT_UNKNOWN )
                {
                    genericsReport( V_ERROR, "Unrecognised protocol type" EOL );
                    return ERR;
                }

                break;

            // ------------------------------------

            case 'P':
                options.paceDelay = atoi( optarg );

                if ( options.paceDelay <= 0 )
                {
                    genericsReport( V_ERROR, "paceDelay is out of range" EOL );
                    return ERR;
                }

                break;

            // ------------------------------------

            case 'O':
                options.odoptions = optarg;
                break;

            // ------------------------------------
            case 'v':
                if ( !isdigit( *optarg ) )
                {
                    genericsReport( V_ERROR, "-v requires a numeric argument." EOL );
                    return ERR;
                }

                genericsSetReportLevel( atoi( optarg ) );
                break;

            // ------------------------------------
            case 't':
                if ( !_parseNumber( optarg, 1, 255, &num ) )
                {
                    genericsReport( V_ERROR, "tag out of range" EOL );
                    return ERR;
                }

                options.tag = num;
                break;

            // ------------------------------------
            case 'R':
                options.reportFilenames = true;
                break;

            // ------------------------------------
            case 's':
                options.server = optarg;
                serverExplicit = true;

                // See if we have an optional port number too
                char *a = optarg;

                while ( ( *a ) && ( *a != ':' ) )
                {
                    a++;
                }

                if ( *a == ':' )
                {
                    *a = 0;
                    options.port = atoi( ++a );

                    /* Only a port that was really given counts, the default is always non-zero */
                    portExplicit = ( options.port != 0 );
                }

                if ( !options.port )
                {
                    options.port = NWCLIENT_SERVER_PORT;
                }

                break;

            // ------------------------------------
            case 'x':
                options.endTerminate = true;
                break;

            // ------------------------------------
            case 'h':
                _printHelp( argv[0] );
                exit( 0 );

            // ------------------------------------
            case 'V':
                _printVersion();
                exit( 0 );

            // ------------------------------------
            case '?':
                if ( optopt == 'b' )
                {
                    genericsReport( V_ERROR, "Option '%c' requires an argument." EOL, optopt );
                }
                else if ( !isprint ( optopt ) )
                {
                    genericsReport( V_ERROR, "Unknown option character `\\x%x'." EOL, optopt );
                }

                return ERR;

            // ------------------------------------
            default:
                genericsReport( V_ERROR, "Unknown option %c" EOL, optopt );
                return ERR;
                // ------------------------------------
        }

    /* What is on the other end of an explicit server cannot be known, so the protocol has to be given with it */
    if ( serverExplicit && !protExplicit )
    {
        genericsReport( V_ERROR, "Protocol (-p) must be given when server (-s) is given" EOL );
        return ERR;
    }

    /* ITM is served on the legacy port, so that is the one to use unless told otherwise */
    if ( ( options.protocol == PROT_ITM ) && !portExplicit )
    {
        options.port = NWCLIENT_SERVER_PORT;
    }

    if ( !options.elffile )
    {
        genericsReport( V_ERROR, "Elf File not specified" EOL );
        return ERR;
    }

    genericsReport( V_INFO, "orbtop version " GIT_DESCRIBE EOL );

    if ( options.file )
    {
        genericsReport( V_INFO, "Pace Delay       : %dus" EOL, options.paceDelay );
        genericsReport( V_INFO, "Input File       : %s%s" EOL, options.file, options.endTerminate ? " (Terminate on exhaustion)" : "" );
    }
    else
    {
        genericsReport( V_INFO, "Server           : %s:%d" EOL, options.server, options.port );
    }

    genericsReport( V_INFO, "Delete Mat       : %s" EOL, options.deleteMaterial ? options.deleteMaterial : "None" );
    genericsReport( V_INFO, "Elf File         : %s" EOL, options.elffile );
    genericsReport( V_INFO, "ForceSync        : %s" EOL, options.forceITMSync ? "true" : "false" );
    genericsReport( V_INFO, "C++ Demangle     : %s" EOL, options.demangle ? "true" : "false" );
    genericsReport( V_INFO, "Display Interval : %" PRId64 " ms" EOL, options.displayInterval / 1000 );
    genericsReport( V_INFO, "Log File         : %s" EOL, options.logfile ? options.logfile : "None" );
    genericsReport( V_INFO, "Objdump options  : %s" EOL, options.odoptions ? options.odoptions : "None" );

    switch ( options.protocol )
    {
        case PROT_OFLOW:
            genericsReport( V_INFO, "Decoding OFLOW (Orbuculum) with ITM in stream %d" EOL, options.tag );
            break;

        case PROT_ITM:
            genericsReport( V_INFO, "Decoding ITM" EOL );
            break;

        default:
            genericsReport( V_ERROR, "Decoding unknown" EOL );
            return ERR;
    }

    if ( ( options.endTerminate ) && ( !options.file ) )
    {
        genericsReport( V_ERROR, "Terminate at end of file only makes sense when input is from a file" EOL );
        return ERR;
    }

    if ( ( options.paceDelay ) && ( !options.file ) )
    {
        genericsReport( V_ERROR, "Pace Delay only makes sense when input is from a file" EOL );
        return ERR;
    }

    return OK;
}
// ====================================================================================================

static void _OFLOWpacketRxed ( struct OFLOWFrame *p, void *param )

{
    if ( !p->good )
    {
        genericsReport( V_INFO, "Bad packet received" EOL );
    }
    else
    {
        if ( p->tag == options.tag )
        {
            for ( int i = 0; i < p->len; i++ )
            {
                _itmPumpProcess( p->d[i] );
            }
        }
    }
}

// ====================================================================================================

static void _resetDecodeState( void )

/* Put everything that follows the flow back to its starting state. This is needed for every new connection, */
/* as whatever was half received, or was in progress on the target, has nothing to do with what comes next.  */

{
    /* Drop any packet that was part received, which the init on its own leaves in progress */
    ITMDecoderForceSync( &_r.i, false );
    ITMDecoderInit( &_r.i, options.forceITMSync );

    memset( &_r.c, 0, sizeof( _r.c ) );
    OFLOWInit( &_r.c );

    /* The sequencer gets a new buffer each time it is initialised, so let the old one go first */
    free( _r.d.pbuffer );
    MSGSeqInit( &_r.d, &_r.i, MSG_REORDER_BUFLEN );

    if ( !_r.d.pbuffer )
    {
        genericsExit( -1, "Out of memory" EOL );
    }

    _flushHash();
    memset( _r.er, 0, sizeof( _r.er ) );
    memset( _r.dwt_event_acc, 0, sizeof( _r.dwt_event_acc ) );
    _r.currentException = NO_EXCEPTION;
    _r.erDepth = 0;
    _r.sleeps = 0;
    _r.timeStamp = 0;
    _r.lastReportTicks = 0;

    /* The decoder statistics were zeroed, so the copies they are compared against have to follow */
    _r.ITMoverflows = _r.SWPkt = _r.TSPkt = _r.HWPkt = 0;
}
// ====================================================================================================
static struct Stream *_openStream( void )
{
    if ( options.file != NULL )
    {
        return streamCreateFile( options.file );
    }
    else
    {
        return streamCreateSocket( options.server, options.port );
    }
}

// ====================================================================================================
static void _intHandler( int sig )

{
    /* CTRL-C exit is not an error... */
    _r.ending = true;
}
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Externally available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
int main( int argc, char *argv[] )

{
    uint8_t cbw[TRANSFER_SIZE];

    /* Output variables for interval report */
    uint32_t total;
    uint32_t reportLines = 0;
    struct reportLine *report;
    bool alreadyReported = false;
    bool symbolsValid = true;
    int64_t nextSymbolCheck = 0;

    int64_t remainTime;
    int64_t thisTime;
    struct timeval tv;
    enum ReceiveResult receiveResult = RECEIVE_RESULT_OK;
    size_t receivedSize = 0;
    enum symbolErr r;

    if ( OK != _processOptions( argc, argv ) )
    {
        exit( -EINVAL );
    }

    genericsScreenHandling( !options.mono );

    /* Check we've got _some_ symbols to start from */
    r = SymbolSetCreate( &_r.s, options.elffile, options.deleteMaterial, options.demangle, true, true, options.odoptions );

    switch ( r )
    {
        case SYMBOL_NOELF:
            genericsExit( -1, "Elf file or symbols in it not found" EOL );
            break;

        case SYMBOL_NOOBJDUMP:
            genericsExit( -1, "No objdump found" EOL );
            break;

        case SYMBOL_UNSPECIFIED:
            genericsExit( -1, "Unknown error in symbol subsystem" EOL );
            break;

        default:
            break;
    }

    genericsReport( V_WARN, "Loaded %s" EOL, options.elffile );

    if ( _r.s )
    {
        genericsReport( V_INFO, "Files:      %d" EOL "Functions: %d" EOL "Source:    %d" EOL, _r.s->fileCount, _r.s->functionCount, _r.s->sourceCount );
    }


    /* Reset the handlers before we start */
    _resetDecodeState();

    /* Find out now if the output files can be written, and not on every interval with nothing said */
    if ( options.outfile )
    {
        _r.outfileTmp = ( char * )malloc( strlen( options.outfile ) + sizeof( OUTFILE_TMP_SUFFIX ) );
        MEMCHECK( _r.outfileTmp, -ENOMEM );
        strcpy( _r.outfileTmp, options.outfile );
        strcat( _r.outfileTmp, OUTFILE_TMP_SUFFIX );

        FILE *t = fopen( _r.outfileTmp, "w" );

        if ( !t )
        {
            genericsExit( -ENOENT, "Couldn't open output file %s" EOL, _r.outfileTmp );
        }

        fclose( t );
        remove( _r.outfileTmp );
    }

    if ( options.logfile )
    {
        FILE *t = fopen( options.logfile, "a" );

        if ( !t )
        {
            genericsExit( -ENOENT, "Couldn't open record file %s" EOL, options.logfile );
        }

        fclose( t );
    }

    /* This ensures the signal handler gets called */
    if ( SIG_ERR == signal( SIGINT, _intHandler ) )
    {
        genericsExit( -1, "Failed to establish Int handler" EOL );
    }

    /* First interval will be from startup to first packet arriving */
    _r.lastReportus = _timestamp();
    _r.currentException = NO_EXCEPTION;

    /* Open file for JSON output if we have one */
    if ( options.json )
    {
        if ( _jsonToScreen() )
        {
            _r.jsonfile = stdout;
        }
        else
        {
            _r.jsonfile = fopen( options.json, "w" );

            if ( !_r.jsonfile )
            {
                perror( "Couldn't open json output file" );
                return -ENOENT;
            }
        }
    }

    while ( !_r.ending )
    {
        struct Stream *stream = _openStream();

        if ( stream == NULL )
        {
            if ( !alreadyReported )
            {
                genericsReport( V_ERROR, "No connection" EOL );
                alreadyReported = true;
            }

            usleep( 500 * 1000 );
            continue;
        }

        alreadyReported = false;

        if ( !_jsonToScreen() )
        {
            genericsFPrintf( stderr, CLEAR_SCREEN "Connected..." EOL );
        }

        /* ...just in case we have any state or readings from a previous incantation */
        _resetDecodeState();

        thisTime = _r.lastReportus = _timestamp();

        while ( !_r.ending )
        {
            remainTime = ( ( _r.lastReportus + options.displayInterval - thisTime ) );

            if ( remainTime > 0 )
            {
                tv.tv_sec = remainTime / 1000000;
                tv.tv_usec  = remainTime % 1000000;
                receiveResult = stream->receive( stream, cbw, TRANSFER_SIZE, &tv, &receivedSize );
            }
            else
            {
                receiveResult = RECEIVE_RESULT_OK;
                receivedSize = 0;
            }

            thisTime = _timestamp();

            if ( receiveResult == RECEIVE_RESULT_ERROR )
            {
                /* Something went wrong in the receive */
                break;
            }

            if ( receiveResult == RECEIVE_RESULT_EOF )
            {
                if ( options.endTerminate )
                {
                    /* Nothing more is coming, so report what there is and leave */
                    _r.ending = true;
                }
                else
                {
                    /* Hopefully a later loop will get more data, but don't spin while waiting for it */
                    usleep( ( remainTime < EOF_POLL_INTERVAL_US ) ? remainTime : EOF_POLL_INTERVAL_US );
                    thisTime = _timestamp();
                }
            }

            /* Check to make sure our symbols are still appropriate */
            if ( ( !_r.s ) || ( thisTime >= nextSymbolCheck ) )
            {
                symbolsValid = SymbolSetValid( &_r.s, options.elffile );
                nextSymbolCheck = thisTime + SYMBOL_CHECK_INTERVAL_US;
            }

            if ( !symbolsValid )
            {
                /* Make sure old references are invalidated */
                _flushHash();

                r = SymbolSetCreate( &_r.s, options.elffile, options.deleteMaterial, options.demangle, true, true, options.odoptions );

                switch ( r )
                {
                    case SYMBOL_NOELF:
                        genericsReport( V_WARN, "Elf file or symbols in it not found" EOL );
                        break;

                    case SYMBOL_NOOBJDUMP:
                        genericsExit( -1, "No objdump found" EOL );
                        break;

                    case SYMBOL_UNSPECIFIED:
                        /* Most likely the file was caught while it was being rebuilt, so this is not the end */
                        genericsReport( V_WARN, "Elf file could not be read, will try again" EOL );
                        break;

                    default:
                        break;
                }

                if ( SYMBOL_OK != r )
                {
                    usleep( 1000000L );
                    continue;
                }

                symbolsValid = true;
                genericsReport( V_WARN, "Loaded %s" EOL, options.elffile );

                if ( _r.s )
                {
                    genericsReport( V_INFO, "Files:      %d" EOL "Functions: %d" EOL "Source:    %d" EOL, _r.s->fileCount, _r.s->functionCount, _r.s->sourceCount );
                }
            }



            if ( receivedSize )
            {
                if ( PROT_OFLOW == options.protocol )
                {
                    OFLOWPump( &_r.c, cbw, receivedSize, _OFLOWpacketRxed, &_r );
                }
                else
                {
                    /* Pump all of the data through the protocol handler */
                    uint8_t *c = cbw;

                    while ( receivedSize > 0 )
                    {
                        _itmPumpProcess( *c++ );
                        receivedSize--;
                    }
                }
            }

            /* See if its time to post-process it */
            if ( ( receiveResult == RECEIVE_RESULT_TIMEOUT ) || ( remainTime <= 0 ) ||
                    ( ( receiveResult == RECEIVE_RESULT_EOF ) && options.endTerminate ) )
            {
                /* Create the report that we will output */
                total = _consolodateReport( &report, &reportLines );

                if ( options.json )
                {
                    _outputJson( _r.jsonfile, total, reportLines, report, thisTime );
                }

                if ( !_jsonToScreen() )
                {
                    _outputTop( total, reportLines, report, thisTime );
                }

                /* ... and we are done with the report now, get rid of it */
                free( report );

                /* The hash of seen addresses stays, with its counts already zeroed by the report, so that the */
                /* addresses in it do not have to be looked up again. It only goes when the symbols change.    */

                /* ...and zero the exception records */
                for ( uint32_t e = 0; e < MAX_EXCEPTIONS; e++ )
                {
                    _r.er[e].visits = _r.er[e].maxDepth = _r.er[e].totalTime = _r.er[e].minTime = _r.er[e].maxTime = _r.er[e].maxWallTime = 0;
                }

                /* ... and the event counters */
                for ( uint32_t i = 0; i < DWT_NUM_EVENTS; i++ )
                {
                    _r.dwt_event_acc[i] = 0;
                }


                /* It's safe to update these here because the ticks won't be updated until more
                 * records arrive. */
                if ( _r.ITMoverflows != ITMDecoderGetStats( &_r.i )->overflow )
                {
                    /* We had an overflow, so can't safely track max depth ... reset it */
                    _r.erDepth = 0;
                }

                _r.ITMoverflows = ITMDecoderGetStats( &_r.i )->overflow;
                _r.SWPkt = ITMDecoderGetStats( &_r.i )->SWPkt;
                _r.TSPkt = ITMDecoderGetStats( &_r.i )->TSPkt;
                _r.HWPkt = ITMDecoderGetStats( &_r.i )->HWPkt;
                _r.lastReportus =  thisTime;
                _r.lastReportTicks = _r.timeStamp;

                /* Check to make sure there's not an unexpected TPIU in here */
                if ( ITMDecoderGetStats( &_r.i )->tpiuSyncCount )
                {
                    genericsReport( V_WARN, "Got a TPIU sync while decoding ITM...did you miss a -t option?" EOL );
                    ITMDecoderGetStats( &_r.i )->tpiuSyncCount = 0;
                }
            }

            if ( options.paceDelay )
            {
                usleep( options.paceDelay );
            }
        }

        stream->close( stream );
        free( stream );
    }

    if ( !_r.ending && ( !ITMDecoderGetStats( &_r.i )->tpiuSyncCount ) )
    {
        genericsReport( V_ERROR, "Read failed" EOL );
    }

    if ( ( _r.jsonfile ) && ( _r.jsonfile != stdout ) )
    {
        fclose( _r.jsonfile );
    }

    /* Leaving because we were asked to, by CTRL-C or by the end of the file, is not an error */
    return _r.ending ? 0 : -ESRCH;
}
// ====================================================================================================
