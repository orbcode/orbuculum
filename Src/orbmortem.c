/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Post mortem monitor for parallel trace
 * ======================================
 *
 */

#include <stdarg.h>
#include <inttypes.h>
#include <fcntl.h>
#include <ctype.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <stdio.h>
#include <assert.h>
#include <strings.h>
#include <string.h>
#include <signal.h>
#include <getopt.h>
#include <unistd.h>

#include "git_version_info.h"
#include "generics.h"
#include "nw.h"
#include "traceDecoder.h"
#include "oflow.h"
#include "loadelf.h"
#include "sio.h"
#include "stream.h"

#define MAX_EXCEPTION_RUN   (65536)          /* Furthest (in bytes) we will run linearly to reach an exception point */
#define REMOTE_SERVER       "localhost"

enum Prot { PROT_OFLOW, PROT_ETM, PROT_UNKNOWN };
const char *protString[] = {"OFLOW", "ETM", NULL};

#define SCRATCH_STRING_LEN  (65535)     /* Max length for a string under construction */
//#define DUMP_BLOCK
#define DEFAULT_PM_BUFLEN_K (32)        /* Default size of the Postmortem buffer */
#define OP_BLOCK_LINES      (4096)      /* Number of lines that the output buffer is extended by at a time */
#define MAX_TAGS            (10)        /* How many tags we will allow */

#define INTERVAL_TIME_MS    (1000)      /* Intervaltime between acculumator resets */
#define HANG_TIME_MS        (200)       /* Time without a packet after which we dump the buffer */
#define TICK_TIME_MS        (100)       /* Time intervals for screen updates and keypress check */

/* Record for options, either defaults or from command line */
struct Options
{
    /* Source information */
    char *file;                         /* File host connection */
    char *reportFile;                   /* Non-interactive mode; file to write the report to */
    bool fileTerminate;                 /* Terminate when file read isn't successful */
    char *deleteMaterial;               /* Material to delete off front end of filenames */
    bool demangle;                      /* Indicator that C++ should be demangled */

    char *elffile;                      /* File to use for symbols etc. */
    char *odoptions;                    /* Options to pass directly to objdump */

    int buflen;                         /* Length of post-mortem buffer, in bytes */
    int tag;                            /* which OFLOW stream are we decoding? */
    int port;                           /* Source information */
    char *server;
    enum Prot commProt;
    bool mono;                          /* Supress colour in output */
    enum TRACEprotocol traceProt;       /* Encoding protocol to use */
    bool noAltAddr;                     /* Flag to *not* use alternate addressing */
    char *openFileCL;                   /* Command line for opening refernced file */

    bool withDebugText;                 /* Include debug text (hidden in) output...screws line numbering a bit */
    bool wfxIsBranch;                   /* WFI and WFE are traced as if they were branches (ETMv4 TRCIDR2.WFXMODE) */
    uint32_t specDepth;                 /* Maximum speculation depth of the trace source (ETMv4 TRCIDR8.MAXSPEC) */
} _options =
{
    .port      = OFCLIENT_SERVER_PORT,
    .server    = REMOTE_SERVER,
    .demangle  = true,
    .traceProt = TRACE_PROT_ETM35,
    .tag       = 2,
    .buflen    = DEFAULT_PM_BUFLEN_K * 1024
};

/* A block of received data */
struct dataBlock
{
    ssize_t fillLevel;
    uint8_t buffer[TRANSFER_SIZE];
};

/* Materials required to be maintained across callbacks for output construction */
struct opConstruct
{
    uint32_t currentFileindex;           /* The filename we're currently in */
    struct symbolFunctionStore *currentFunctionptr;       /* The function we're currently in */
    uint32_t currentLine;                /* The line we're currently in */
    uint32_t workingAddr;                /* The address we're currently in */
};

/* Maximum depth of call stack, defined Section 5.3 or ARM IHI0064H.a ID120820 */
#define MAX_CALL_STACK (15)

/* What it takes to take back the most recently reported instruction. ETMv3 reports an instruction and then, */
/* in the exception that follows, may say that it was cancelled and did not happen (IHI0014Q 7.5.2, 7.6.1). */
/* Return address given for an exception entered straight from the end of another one */
#define EXC_TAILCHAINED (0xfffffffeU)

struct opUndo
{
    bool valid;                          /* There is an instruction that can be taken back */
    int32_t firstLine;                   /* The lines of output that it made */
    int32_t endLine;
    int32_t exitLine;                    /* Line of an exception return reported since, or -1 */
    struct opConstruct op;               /* How things were before it */
    symbolMemaddr callStack[MAX_CALL_STACK];
    int stackDepth;
    bool stackDelPending;
};

struct RunTime
{
    struct TRACEDecoder i;
    struct OFLOW c;
    const char *progName;               /* Name by which this program was called */

    struct symbol *s;                   /* Symbols read from elf */
    bool     ending;                    /* Flag indicating app is terminating */
    bool     singleShot;                /* Flag indicating take a single buffer then stop */
    uint64_t newTotalBytes;             /* Number of bytes of real data transferred in total */
    uint64_t oldTotalBytes;             /* Old number of bytes of real data transferred in total */
    uint64_t oldTotalIntervalBytes;     /* Number of bytes transferred in previous interval */
    uint64_t oldTotalHangBytes;         /* Number of bytes transferred in previous hang interval */

    uint8_t *pmBuffer;                  /* The post-mortem buffer */
    int wp;                             /* Index pointers for ring buffer */
    int rp;

    struct sioline *opText;             /* Text of the output buffer */
    int32_t lineNum;                    /* Current line number in output buffer */
    int32_t numLines;                   /* Number of lines in the output buffer */

    int32_t diveline;                   /* Line number we're currently diving into */
    char *divefile;                     /* Filename we're currently diving into */
    bool diving;                        /* Flag indicating we're diving into a file at the moment */

    struct sioline *fileopText;         /* The text lines of the file we're diving into */
    int32_t filenumLines;               /* ...and how many lines of it there are */

    bool held;                          /* If we are actively collecting data */

    struct SIOInstance *sio;            /* Our screen IO instance for managed I/O */

    struct dataBlock rawBlock;          /* Datablock received from distribution */

    struct opConstruct op;              /* The mechanical elements for creating the output buffer */
    struct opUndo undo;                 /* ...and for taking the last instruction back out of it */
    bool exitNoAddr;                    /* ETMv3: There has been a return from exception, and no address since */

    struct Options *options;            /* Our runtime configuration */

    bool traceRunning;                  /* Set if we are currently receiving trace */
    uint32_t context;                   /* Context we are currently working under */
    symbolMemaddr callStack[MAX_CALL_STACK]; /* Stack of calls */
    unsigned int stackDepth;            /* Maximum stack depth */
    bool stackDelPending;               /* Possibility to remove an entry from the stack, if address not given */
    bool flowLostReported;              /* Atoms are being dropped for want of an address, and that has been said */
} _r;

/* For opening the editor (Shift-Right-Arrow) the following command lines work for a few editors;
 *
 * emacs; -c "emacs +%l %f"
 * codium; -c "codium  -g %f:%l"
 * eclipse; -c "eclipse %f:%l"
 */

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Private routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
static void _doExit( void ); /* Forward definition needed */
// ====================================================================================================
static void _intHandler( int sig )

/* Catch CTRL-C so things can be cleaned up properly via atexit functions */
{
    /* CTRL-C exit is not an error... */
    exit( 0 );
}
// ====================================================================================================
static void _printHelp( const char *const progName )

{
    genericsFPrintf( stderr, "Usage: %s [options]" EOL, progName );
    genericsFPrintf( stderr, "    -A, --alt-addr-enc: Do not use alternate address encoding" EOL );
    genericsFPrintf( stderr, "    -b, --buffer-len:   <Length> Length of post-mortem buffer, in KBytes (Default %d KBytes)" EOL, DEFAULT_PM_BUFLEN_K );
    genericsFPrintf( stderr, "    -C, --editor-cmd:   <command> Command line for external editor (%%f = filename, %%l = line)" EOL );
    genericsFPrintf( stderr, "    -D, --no-demangle:  Switch off C++ symbol demangling" EOL );
    genericsFPrintf( stderr, "    -d, --del-prefix:   <String> Material to delete off the front of filenames" EOL );
    genericsFPrintf( stderr, "    -e, --elf-file:     <ElfFile> to use for symbols and source" EOL );
    genericsFPrintf( stderr, "    -E, --eof:          When reading from file, terminate at end of file" EOL );
    genericsFPrintf( stderr, "    -f, --input-file:   <filename>: Take input from specified file" EOL );
    genericsFPrintf( stderr, "    -h, --help:         This help" EOL );
    genericsFPrintf( stderr, "    -M, --no-colour:    Supress colour in output" EOL );
    genericsFPrintf( stderr, "    -o, --output-file:  <filename> Non-interactive; decode the file given with -f, write report to <filename> and exit" EOL );
    genericsFPrintf( stderr, "    -O, --objdump-opts: <options> Options to pass directly to objdump" EOL );
    genericsFPrintf( stderr, "    -p, --protocol:     { OFLOW ETM } Protocol to communicate, default is OFLOW. Must be given if -s is" EOL );
    genericsFPrintf( stderr, "    -P, --trace-proto:  { " );

    for ( int i = TRACE_PROT_LIST_START; i < TRACE_PROT_NUM; i++ )
    {
        genericsFPrintf( stderr, "%s ", TRACEDecodeGetProtocolName( i ) );
    }

    genericsFPrintf( stderr, "} trace protocol to use, default is %s" EOL, TRACEDecodeGetProtocolName( TRACE_PROT_LIST_START ) );
    genericsFPrintf( stderr, "    -s, --server:       <Server>:<Port> to use" EOL );
    genericsFPrintf( stderr, "    -S, --spec-depth:   <n> Maximum speculation depth of an ETMv4 source (TRCIDR8), default 0. Needed if it cancels trace" EOL );
    genericsFPrintf( stderr, "    -t, --tag:          <stream>: Which OFLOW tag to use (normally 2)" EOL );
    genericsFPrintf( stderr, "    -v, --verbose:      <level> Verbose mode 0(errors)..3(debug)" EOL );
    genericsFPrintf( stderr, "    -V, --version:      Print version and exit" EOL );
    genericsFPrintf( stderr, "    -W, --wfx-branch:   WFI and WFE are traced as branches (ETMv4 sources with TRCIDR2.WFXMODE set)" EOL );
    genericsFPrintf( stderr, EOL "(Legacy protocol will connect one port higher than that set in -s)" EOL );
    genericsFPrintf( stderr,     "(This will automatically select the second output stream from orbuculum.)" EOL );
    genericsFPrintf( stderr, EOL "Environment Variables;" EOL );
    genericsFPrintf( stderr, "  OBJDUMP: to use non-standard objdump binary" EOL );
}
// ====================================================================================================
void _printVersion( void )

{
    genericsFPrintf( stderr, "orbmortem version " GIT_DESCRIBE );
}
// ====================================================================================================
static struct option _longOptions[] =
{
    {"alt-addr-enc", no_argument, NULL, 'A'},
    {"buffer-len", required_argument, NULL, 'b'},
    {"editor-cmd", required_argument, NULL, 'C'},
    {"no-demangle", no_argument, NULL, 'D'},
    {"del-prefix", required_argument, NULL, 'd'},
    {"elf-file", required_argument, NULL, 'e'},
    {"eof", no_argument, NULL, 'E'},
    {"input-file", required_argument, NULL, 'f'},
    {"help", no_argument, NULL, 'h'},
    {"no-colour", no_argument, NULL, 'M'},
    {"no-color", no_argument, NULL, 'M'},
    {"output-file", required_argument, NULL, 'o'},
    {"objdump-opts", required_argument, NULL, 'O'},
    {"trace-proto", required_argument, NULL, 'P'},
    {"protocol", required_argument, NULL, 'p'},
    {"server", required_argument, NULL, 's'},
    {"spec-depth", required_argument, NULL, 'S'},
    {"tag", required_argument, NULL, 't'},
    {"verbose", required_argument, NULL, 'v'},
    {"version", no_argument, NULL, 'V'},
    {"wfx-branch", no_argument, NULL, 'W'},
    {NULL, no_argument, NULL, 0}
};
// ====================================================================================================
static bool _processOptions( int argc, char *argv[], struct RunTime *r )

{
    int c, optionIndex = 0;
    bool protExplicit = false;
    bool serverExplicit = false;
    bool portExplicit = false;

    while ( ( c = getopt_long ( argc, argv, "Ab:C:Dd:Ee:f:hVMo:O:p:P:s:S:t:v:wW", _longOptions, &optionIndex ) ) != -1 )
        switch ( c )
        {
            // ------------------------------------
            case 'A':
                r->options->noAltAddr = true;
                break;

            // ------------------------------------
            case 'b':
                r->options->buflen = atoi( optarg ) * 1024;
                break;

            // ------------------------------------
            case 'C':
                r->options->openFileCL = optarg;
                break;

            // ------------------------------------
            case 'D':
                r->options->demangle = false;
                break;

            // ------------------------------------
            case 'd':
                r->options->deleteMaterial = optarg;
                break;

            // ------------------------------------
            case 'E':
                r->options->fileTerminate = true;
                break;

            // ------------------------------------

            case 'e':
                r->options->elffile = optarg;
                break;

            // ------------------------------------

            case 'f':
                r->options->file = optarg;
                break;

            // ------------------------------------

            case 'h':
                _printHelp( r->progName );
                return false;

            // ------------------------------------
            case 'V':
                _printVersion();
                return false;

            // ------------------------------------

            case 'M':
                r->options->mono = true;
                break;

            // ------------------------------------
            case 'o':
                r->options->reportFile = optarg;
                break;

            // ------------------------------------
            case 'O':
                r->options->odoptions = optarg;
                break;

            // ------------------------------------
            case 'P':

                /* Index through protocol strings looking for match or end of list */
                for ( r->options->traceProt = TRACE_PROT_LIST_START;
                        ( ( r->options->traceProt != TRACE_PROT_NUM ) && strcasecmp( optarg, TRACEDecodeGetProtocolName( r->options->traceProt ) ) );
                        r->options->traceProt++ )
                {}

                break;

            // ------------------------------------

            case 'p':
                r->options->commProt = PROT_UNKNOWN;
                protExplicit = true;

                for ( int i = 0; protString[i]; i++ )
                {
                    if ( !strcmp( protString[i], optarg ) )
                    {
                        r->options->commProt = i;
                        break;
                    }
                }

                if ( r->options->commProt == PROT_UNKNOWN )
                {
                    genericsReport( V_ERROR, "Unrecognised protocol type" EOL );
                    return false;
                }

                break;

            // ------------------------------------

            case 'S':
                r->options->specDepth = ( uint32_t )strtoul( optarg, NULL, 0 );
                break;

            // ------------------------------------

            case 's':
                serverExplicit = true;
                r->options->server = optarg;

                // See if we have an optional port number too
                char *a = optarg;

                while ( ( *a ) && ( *a != ':' ) )
                {
                    a++;
                }

                if ( *a == ':' )
                {
                    *a = 0;
                    r->options->port = atoi( ++a );

                    /* Only a port that was really given counts, the default is always non-zero */
                    portExplicit = ( r->options->port != 0 );
                }

                if ( !r->options->port )
                {
                    r->options->port = NWCLIENT_SERVER_PORT;
                }

                break;

            // ------------------------------------

            case 't':
                r->options->tag = atoi( optarg );
                break;

            // ------------------------------------

            case 'v':
                if ( !isdigit( *optarg ) )
                {
                    genericsReport( V_ERROR, "-v requires a numeric argument." EOL );
                    return false;
                }

                genericsSetReportLevel( atoi( optarg ) );
                break;

            // ------------------------------------

            case 'W':
                r->options->wfxIsBranch = true;
                break;

            // ------------------------------------
            case 'w':
                r->options->withDebugText = true;
                break;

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

                return false;

            // ------------------------------------
            default:
                genericsReport( V_ERROR, "Unrecognised option '%c'" EOL, c );
                return false;
                // ------------------------------------
        }

    /* What is on the other end of an explicit server cannot be known, so the protocol has to be given with it */
    if ( serverExplicit && !protExplicit )
    {
        genericsReport( V_ERROR, "Protocol (-p) must be given when server (-s) is given" EOL );
        return false;
    }

    /* A legacy ETM flow is served on the ETM legacy port, so that is the one to use unless told otherwise */
    if ( ( r->options->commProt == PROT_ETM ) && !portExplicit )
    {
        r->options->port = NWCLIENT_ETM_SERVER_PORT;
    }

    /* ... and dump the config if we're being verbose */
    genericsReport( V_INFO, "orbmortem version " GIT_DESCRIBE EOL );

    if ( r->options->withDebugText )
    {
        genericsReport( V_INFO, "Incoporate debug text in output buffer" EOL );
    }

    if ( r->options->file )
    {
        genericsReport( V_INFO, "Input File       : %s", r->options->file );
    }
    else
    {
        genericsReport( V_INFO, "Server           : %s:%d" EOL, r->options->server, r->options->port );
    }

    genericsReport( V_INFO, "Elf File         : %s" EOL, r->options->elffile );

    if ( r->options->traceProt >= TRACE_PROT_NONE )
    {
        genericsExit( V_ERROR, "Unrecognised decode protocol" EOL );
    }
    else
    {
        genericsReport( V_INFO, "Protocol         : %s" EOL, TRACEDecodeGetProtocolName( r->options->traceProt ) );
    }

    if ( ( r->options->traceProt == TRACE_PROT_MTB ) && ( !r->options->file ) )
    {
        genericsExit( V_ERROR, "MTB only makes sense when input is from a file" EOL );
    }

    if ( !r->options->elffile )
    {
        genericsExit( V_ERROR, "Elf File not specified" EOL );
    }

    if ( ( r->options->reportFile ) && ( !r->options->file ) )
    {
        genericsExit( V_ERROR, "Report output is only available when input is from a file" EOL );
    }

    if ( !r->options->buflen )
    {
        genericsExit( -1, "Illegal value for Post Mortem Buffer length" EOL );
    }

    switch ( r->options->commProt )
    {
        case PROT_OFLOW:
            genericsReport( V_INFO, "Decoding OFLOW with ETM in stream %d" EOL, r->options->tag );
            break;

        case PROT_ETM:
            genericsReport( V_INFO, "Decoding ETM directly in legacy flow" EOL );
            break;

        default:
            genericsReport( V_INFO, "Decoding unknown" EOL );
            break;
    }

    return true;
}
// ====================================================================================================
static void _processBlock( struct RunTime *r )

/* Generic block processor for received data */

{
    uint8_t *c = r->rawBlock.buffer;
    uint32_t y = r->rawBlock.fillLevel;

    genericsReport( V_DEBUG, "RXED Packet of %d bytes" EOL, y );

    if ( y )
    {
#ifdef DUMP_BLOCK
        fprintf( stderr, EOL );

        while ( y-- )
        {
            fprintf( stderr, "%02X ", *c++ );

            if ( !( y % 16 ) )
            {
                fprintf( stderr, EOL );
            }
        }

        c = r->rawBlock.buffer;
        y = r->rawBlock.fillLevel;
#endif

        r->newTotalBytes += y;

        while ( y-- )
        {
            r->pmBuffer[r->wp] = *c++;
            uint32_t nwp = ( r->wp + 1 ) % r->options->buflen;

            if ( nwp == r->rp )
            {
                if ( r->singleShot )
                {
                    r->held = true;
                    return;
                }
                else
                {
                    r->rp = ( r->rp + 1 ) % r->options->buflen;
                }
            }

            r->wp = nwp;
        }
    }
}

// ====================================================================================================
static bool _rxAdd( struct RunTime *r, uint8_t c )

{
    r->newTotalBytes ++;

    r->pmBuffer[r->wp] = c;
    uint32_t nwp = ( r->wp + 1 ) % r->options->buflen;

    if ( nwp == r->rp )
    {
        if ( r->singleShot )
        {
            r->held = true;
            return true;
        }
        else
        {
            r->rp = ( r->rp + 1 ) % r->options->buflen;
        }
    }

    r->wp = nwp;
    return false;
}

// ====================================================================================================

static void _OFLOWpacketRxed ( struct OFLOWFrame *p, void *param )

{
    struct RunTime *r = ( struct RunTime * )param;

    if ( !p->good )
    {
        genericsReport( V_INFO, "Bad packet received" EOL );
    }
    else
    {
        if ( p->tag == r->options->tag )
        {
            for ( int i = 0; i < p->len; i++ )
            {
                if ( _rxAdd( r, p->d[i] ) )
                {
                    return;
                }
            }
        }
    }
}

// ====================================================================================================
static void _flushBuffer( struct RunTime *r )

/* Empty the output buffer, and de-allocate its memory */

{
    /* Tell the UI there's nothing more to show */
    if ( r->sio )
    {
        SIOsetOutputBuffer( r->sio, 0, 0, NULL, false );
    }

    /* Remove all of the recorded lines */
    while ( r->numLines-- )
    {
        if ( !r->opText[r->numLines].isRef )
        {
            free( r->opText[r->numLines].buffer );
        }
    }

    /* and the opText buffer */
    free( r->opText );
    r->opText = NULL;
    r->numLines = 0;

    /* ...and the file/line references */
    r->op.currentLine = NO_LINE;
    r->op.currentFileindex = NO_FILE;
    r->op.currentFunctionptr = NULL;
    r->op.workingAddr = NO_DESTADDRESS;
    r->undo.valid = false;
}
// ====================================================================================================
static void _removeOPLines( struct RunTime *r, int32_t first, int32_t end )

/* Take lines [first, end) back out of the output buffer */

{
    if ( ( first < 0 ) || ( end > r->numLines ) || ( first >= end ) )
    {
        return;
    }

    for ( int32_t l = first; l < end; l++ )
    {
        if ( !r->opText[l].isRef )
        {
            free( r->opText[l].buffer );
        }
    }

    memmove( &r->opText[first], &r->opText[end], sizeof( struct sioline ) * ( r->numLines - end ) );

    /* The buffer is left the size that it is. It is extended whenever a line is added to a whole number of blocks, */
    /* so there is always room for the number of lines that there are, and one more unless that is a whole number.  */
    r->numLines -= ( end - first );
}
// ====================================================================================================
// Strdup leak is deliberately ignored. That is the central purpose of this code. It's cleaned
// upin __flushBuffer above.
#pragma GCC diagnostic push
#if !defined(__clang__)
    #pragma GCC diagnostic ignored "-Wanalyzer-malloc-leak"
#endif

static void _growOPBuffer( struct RunTime *r )

/* Make sure that there is room for one more line in the output buffer. It is extended a block of lines at a time; */
/* doing it for every line means moving the whole of it for every line, if the allocator is so minded.             */

{
    if ( ( r->numLines % OP_BLOCK_LINES ) == 0 )
    {
        r->opText = ( struct sioline * )realloc( r->opText, ( sizeof( struct sioline ) ) * ( r->numLines + OP_BLOCK_LINES ) );
        assert( r->opText );
    }
}
// ====================================================================================================
static void _appendToOPBuffer( struct RunTime *r, void *dat, int32_t lineno, enum LineType lt, const char *fmt, ... )

/* Add line to output buffer, in a printf stylee */

{
    char construct[SCRATCH_STRING_LEN];
    va_list va;
    char *p;

    va_start( va, fmt );
    vsnprintf( construct, SCRATCH_STRING_LEN, fmt, va );
    va_end( va );

    /* Make sure we didn't accidentially admit a CR or LF */
    for ( p = construct; ( ( *p ) && ( *p != '\n' ) && ( *p != '\r' ) ); p++ );

    *p = 0;

    _growOPBuffer( r );
    r->opText[r->numLines].buffer = strdup( construct );
    r->opText[r->numLines].lt     = lt;
    r->opText[r->numLines].line   = lineno;
    r->opText[r->numLines].isRef  = false;
    r->opText[r->numLines].dat    = dat;
    r->numLines++;
}
#pragma GCC diagnostic pop

// ====================================================================================================
static void _appendRefToOPBuffer( struct RunTime *r, void *dat, int32_t lineno, enum LineType lt, const char *ref )

/* Add line to output buffer, as a reference (which don't be free'd later) */

{
    _growOPBuffer( r );

    /* This line removes the 'const', but we know to not mess with this line */
    r->opText[r->numLines].buffer = ( char * )ref;
    r->opText[r->numLines].lt     = lt;
    r->opText[r->numLines].line   = lineno;
    r->opText[r->numLines].isRef  = true;
    r->opText[r->numLines].dat    = dat;
    r->numLines++;
}
// ====================================================================================================
static void _traceReport( enum verbLevel l, const char *fmt, ... )

/* Debug reporting stream */

{
    if ( _r.options->withDebugText )
    {
        static char op[SCRATCH_STRING_LEN];

        va_list va;
        va_start( va, fmt );
        vsnprintf( op, SCRATCH_STRING_LEN, fmt, va );
        va_end( va );
        _appendToOPBuffer( &_r, NULL, _r.op.currentLine, LT_DEBUG, op );
    }
}
// ====================================================================================================
static void _addRetToStack( struct RunTime *r, symbolMemaddr p )

{
    if ( r->stackDepth == MAX_CALL_STACK )
    {
        /* Stack is full, so discard the oldest entry to make room for a new one */
        memmove( &r->callStack[0], &r->callStack[1], sizeof( symbolMemaddr ) * ( MAX_CALL_STACK - 1 ) );
        r->stackDepth--;
    }

    r->callStack[r->stackDepth++] = p;
    _traceReport( V_DEBUG, "Pushed %08x to return stack", p );
}
// ====================================================================================================
static void _reportNonflowEvents( struct RunTime *r )

{
    struct TRACECPUState *cpu = TRACECPUState( &r->i );

    if ( TRACEStateChanged( &r->i, EV_CH_TRACESTART ) )
    {
        /* For ETM every one of these is a discontinuity; whatever was happening before it, trace has been off since */
        if ( ( !r->traceRunning ) || ( r->i.protocol != TRACE_PROT_MTB ) )
        {
            _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== TRACE START EVENT ==========" );
            r->traceRunning = true;

            if ( r->i.protocol != TRACE_PROT_MTB )
            {
                /* Nothing is known about where we are until the address that follows arrives */
                r->op.workingAddr = NO_DESTADDRESS;
                r->stackDelPending = false;
                r->undo.valid = false;
            }
        }
    }

    if ( TRACEStateChanged( &r->i, EV_CH_SPECULATIVE ) )
    {
        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Speculative from here on, never confirmed by the trace source ==========" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_SPECLOST ) )
    {
        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT,
                              "========== Trace source cancelled flow from before the trace began, flow not known until next address ==========" );
        r->op.workingAddr = NO_DESTADDRESS;
        r->stackDepth = 0;
        r->stackDelPending = false;
    }

    if ( r->i.protocol == TRACE_PROT_ETM4 )
    {
        /* These only get this far if speculation is not being resolved, or if there is more of it than we were told about */
        if ( TRACEStateChanged( &r->i, EV_CH_CANCELLED ) && cpu->cancelCount )
        {
            _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT,
                               "========== Trace source cancelled %" PRIu32 " element%s already reported, flow above is not what happened (see --spec-depth) ==========",
                               cpu->cancelCount, ( cpu->cancelCount == 1 ) ? "" : "s" );
        }

        if ( TRACEStateChanged( &r->i, EV_CH_MISPREDICT ) )
        {
            _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT,
                                  "========== Trace source reversed a branch already reported, flow above is not what happened (see --spec-depth) ==========" );
            TRACEStateChanged( &r->i, EV_CH_CONDITIONAL );
        }
    }

    if ( TRACEStateChanged( &r->i, EV_CH_OVERFLOW ) || TRACEStateChanged( &r->i, EV_CH_DISCARD ) )
    {
        /* Trace was lost at source. Where we thought we were, and how we got there, no longer means anything, */
        /* so forget it all and wait for the trace to tell us where it has restarted from.                     */
        TRACEStateChanged( &r->i, EV_CH_OVERFLOW );
        TRACEStateChanged( &r->i, EV_CH_TRACESTOP );
        TRACEStateChanged( &r->i, EV_CH_CONDITIONAL );

        /* For ETMv3 the overflow is known of from the I-sync that restarts the trace, and anything that comes with */
        /* that is from after it.                                                                                   */
        if ( TRACEStateChanged( &r->i, EV_CH_DISCARD ) || ( r->i.protocol != TRACE_PROT_ETM35 ) )
        {
            TRACEStateChanged( &r->i, EV_CH_ENATOMS );
        }

        r->undo.valid = false;
        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Trace Overflow, flow information lost ==========" );
        r->op.workingAddr = NO_DESTADDRESS;
        r->stackDepth = 0;
        r->stackDelPending = false;
    }

    if ( TRACEStateChanged( &r->i, EV_CH_VMID ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "*** VMID Set to %" PRIu32, cpu->vmid );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_EX_EXIT ) )
    {
        r->undo.exitLine = r->numLines;

        /* Where this goes to is not something that can be worked out, and the trace may not get to say (tail chaining) */
        if ( r->i.protocol == TRACE_PROT_ETM35 )
        {
            r->op.workingAddr = NO_DESTADDRESS;
            r->stackDelPending = false;
            r->exitNoAddr = true;
        }

        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Exception Exit ==========" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_TSTAMP ) )
    {
        if ( cpu->ts )
        {
            if ( cpu->ts != COUNT_UNKNOWN )
            {
                _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "*** Timestamp %" PRIu64, cpu->ts );
            }
            else
            {
                _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "*** Timestamp unknown" );
            }
        }
    }

    if ( TRACEStateChanged( &r->i, EV_CH_TRIGGER ) )
    {
        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "*** Trigger" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_CLOCKSPEED ) )
    {
        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "*** Change Clockspeed" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_ISLSIP ) )
    {
        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "*** ISLSIP Triggered" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_CYCLECOUNT ) )
    {
        if ( cpu->cycleCount != COUNT_UNKNOWN )
        {
            _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Cycle Count %" PRIu64 ")", cpu->cycleCount );
        }
        else
        {
            _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Cycle Count unknown)" );
        }
    }

    if ( TRACEStateChanged( &r->i, EV_CH_CONDITIONAL ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT,
                           "(Conditional C:%" PRIu32 " R:%" PRIu32 "%s result=%" PRIx32 ")",
                           cpu->condCCount, cpu->condRCount,
                           cpu->condFlush ? " F" : "", cpu->condResult );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_CONTEXTID ) )
    {
        if ( r->context != cpu->contextID )
        {
            _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Context ID is now %" PRIu32 ")", cpu->contextID );
            r->context = cpu->contextID;
        }
    }

    if ( TRACEStateChanged( &r->i, EV_CH_SECURE ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Non-Secure State is now %s)", cpu->nonSecure ? "True" : "False" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_ALTISA ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Using AltISA  is now %s)", cpu->altISA ? "True" : "False" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_HYP ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine,  LT_EVENT, "(Using Hypervisor is now %s)", cpu->hyp ? "True" : "False" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_JAZELLE ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Using Jazelle is now %s)", cpu->jazelle ? "True" : "False" );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_THUMB ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Using Thumb is now %s)", cpu->thumb ? "True" : "False" );
    }
}

// ====================================================================================================
static void _runInstructions( struct RunTime *r, uint64_t incAddr, uint64_t disposition, bool linearRun, bool runToAddr, uint32_t targetAddr )

/* Walk the program flow from the working address, adding source and assembly to the output buffer. Three modes; */
/*   * Atoms     : (!linearRun && !runToAddr) consume incAddr atoms according to disposition                      */
/*   * linearRun : (MTB) Execute everything up to and including targetAddr                                       */
/*   * runToAddr : (ETM4) Execute non-flow instructions up to, but not including, targetAddr                      */

{
    enum instructionClass ic;
    symbolMemaddr newaddr;

    while ( ( incAddr && !linearRun && !runToAddr ) ||
            ( ( r->op.workingAddr <= targetAddr ) && linearRun ) ||
            ( ( r->op.workingAddr < targetAddr ) && runToAddr ) )
    {
        /* Return Stack: Getting here with a candidate return address still in play means that flow has carried on from  */
        /* it with no address being given, so it was good. It has to go before anything else is pushed on top of it. */
        if ( r->stackDelPending )
        {
            if ( r->stackDepth )
            {
                r->stackDepth--;
            }

            r->stackDelPending = false;
            _traceReport( V_DEBUG, "Stack delete committed" );
        }

        if ( r->i.protocol == TRACE_PROT_ETM35 )
        {
            /* This one might yet be taken back, so keep what that would need */
            r->undo.valid = true;
            r->undo.firstLine = r->numLines;
            r->undo.exitLine = -1;
            r->undo.op = r->op;
            r->undo.stackDepth = r->stackDepth;
            r->undo.stackDelPending = r->stackDelPending;
            memcpy( r->undo.callStack, r->callStack, sizeof( r->callStack ) );
        }

        /* Firstly, lets get the source code line...*/
        struct symbolLineStore *l = symbolLineAt( r->s, r->op.workingAddr );

        if ( l )
        {
            /* If we have changed file or function put a header line in */
            if ( l->function )
            {
                /* There is a valid function tag recognised here. If it's a change highlight it in the output. */
                if ( ( l->function->filename != r->op.currentFileindex ) || ( l->function != r->op.currentFunctionptr ) )
                {
                    _appendToOPBuffer( r, l, r->op.currentLine, LT_FILE, "%s::%s", symbolGetFilename( r->s, l->function->filename ), l->function->funcname );
                    r->op.currentFileindex     = l->function->filename;
                    r->op.currentFunctionptr   = l->function;
                    r->op.currentLine = NO_LINE;
                }
            }
            else
            {
                /* We didn't find a valid function, but we might have some information to work with.... */
                if ( ( NO_FILE != r->op.currentFileindex ) || ( NULL != r->op.currentFunctionptr ) )
                {
                    _appendToOPBuffer( r, l, r->op.currentLine, LT_FILE, "Unknown function" );
                    r->op.currentFileindex     = NO_FILE;
                    r->op.currentFunctionptr   = NULL;
                    r->op.currentLine = NO_LINE;
                }
            }
        }

        /* If we have changed line then output the new one */
        if ( l && ( ( l->startline != r->op.currentLine ) ) )
        {
            const char *v = symbolSource( r->s, l->filename, l->startline - 1 );
            r->op.currentLine = l->startline;
            _appendRefToOPBuffer( r, l, r->op.currentLine, LT_SOURCE, v );
        }

        /* Now output the matching assembly, and location updates */
        char *a = symbolDisassembleLine( r->s, &ic, r->op.workingAddr, &newaddr );

        if ( runToAddr && ( ( !a ) || ( ic & LE_IC_JUMP ) ) )
        {
            /* A run up to an exception point can only cover non-flow instructions, anything else is an inconsistency */
            _traceReport( V_DEBUG, "Run to 0x%08x abandoned at 0x%08x", targetAddr, r->op.workingAddr );
            break;
        }

        if ( a )
        {
            /* Calculate if this instruction was executed. This is slightly hairy depending on which protocol we're using;         */
            /*   * ETM3.5: Instructions are executed based on disposition bit (LSB in disposition word)                            */
            /*   * ETM4  : ETM4 everything up to a branch is executed...decision about that branch is based on disposition bit     */
            /*   * MTB   : Everything except jumps are executed, jumps are executed only if they are the last instruction in a run */
            bool insExecuted = (
                                           /* ETM3.5 case - dependent on disposition */
                                           ( ( !linearRun )  && ( r->i.protocol == TRACE_PROT_ETM35 ) && ( disposition & 1 ) ) ||

                                           /* ETM4 case - either not a branch or disposition is 1 */
                                           ( ( !linearRun ) && ( r->i.protocol == TRACE_PROT_ETM4 ) && ( ( !( ic & LE_IC_JUMP ) ) || ( disposition & 1 ) ) ) ||

                                           /* MTB case - a linear run to last address */
                                           ( ( linearRun ) && ( r->i.protocol == TRACE_PROT_MTB ) &&
                                             ( ( ( r->op.workingAddr != targetAddr ) && ( ! ( ic & LE_IC_JUMP ) ) )  ||
                                               ( r->op.workingAddr == targetAddr )
                                             ) ) );
            _appendToOPBuffer( r, l, r->op.currentLine, insExecuted ? LT_ASSEMBLY : LT_NASSEMBLY, a );


            /* Move addressing along */
            if ( ( r->i.protocol != TRACE_PROT_ETM4 ) || ( ic & LE_IC_JUMP ) )
            {
                if ( r->i.protocol == TRACE_PROT_ETM4 )
                {
                    _traceReport( V_DEBUG, "Consumed, %sexecuted (%" PRIu64 " left)",
                                  insExecuted ? "" : "not ", incAddr - 1 );
                }

                disposition >>= 1;
                incAddr--;
            }

            if ( ( ic & LE_IC_CALL ) && insExecuted )
            {
                /* Push the instruction after this if it is a subroutine */
                _traceReport( V_DEBUG, "Call to %08x", newaddr );
                _addRetToStack( r, r->op.workingAddr + ( ( ic & LE_IC_4BYTE ) ? 4 : 2 ) );
            }

            if ( ic & LE_IC_JUMP )
            {
                _traceReport( V_DEBUG, "%sTAKEN JUMP", insExecuted ? "" : "NOT " );

                if ( insExecuted )
                {
                    /* Update working address according to if jump was taken */
                    if ( ic & LE_IC_IMMEDIATE )
                    {
                        _traceReport( V_DEBUG, "Immediate address %8x", newaddr );
                        /* We have a good address, so update with it */
                        r->op.workingAddr = newaddr;
                    }
                    else
                    {
                        /* If there is already a candidate in play then flow continued without an address being given */
                        /* for it, so it was good and can be committed before we go looking for another.              */
                        if ( ( r->stackDelPending ) && ( r->stackDepth ) )
                        {
                            r->stackDepth--;
                        }

                        /* We didn't get the address, so need to park the call stack address if we've got one. Either we won't      */
                        /* get an address (in which case this one was correct), or we will (in which case, do not unstack this one). */
                        if ( r->stackDepth )
                        {
                            r->op.workingAddr = r->callStack[r->stackDepth - 1];
                            _traceReport( V_DEBUG, "Return with stacked candidate to %08x", r->op.workingAddr );
                        }
                        else
                        {
                            /* Nowhere to go until the trace tells us */
                            if ( r->i.protocol != TRACE_PROT_MTB )
                            {
                                r->op.workingAddr = NO_DESTADDRESS;
                            }

                            _traceReport( V_DEBUG, "Return with no stacked candidate" );
                        }

                        r->stackDelPending = true;
                    }
                }
                else
                {
                    /* The branch wasn't taken, so just move along */
                    r->op.workingAddr += ( ic & LE_IC_4BYTE ) ? 4 : 2;
                }
            }
            else
            {
                /* Just a regular instruction, so just move along */
                r->op.workingAddr += ( ic & LE_IC_4BYTE ) ? 4 : 2;
            }
        }
        else
        {
            _appendToOPBuffer( r, l, r->op.currentLine, LT_ASSEMBLY, "%8x:\tASSEMBLY NOT FOUND" EOL, r->op.workingAddr );

            if ( r->i.protocol != TRACE_PROT_MTB )
            {
                /* Execution has gone somewhere that we have no code for. Atoms cannot be followed without knowing what the   */
                /* instructions are, and neither can calls and returns be seen, so there is nothing to be done except wait   */
                /* for the trace to give an address that is known again. The trace source carries on using its return stack */
                /* throughout, so what we have of it has to go too; anything pushed from here on will still be good.        */
                _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== No code at this address, flow not known until next address ==========" );
                r->op.workingAddr = NO_DESTADDRESS;
                r->stackDepth = 0;
                r->stackDelPending = false;
                r->flowLostReported = true;

                /* This is still something that the trace source might take back; a fetch that faults is traced, */
                /* and then cancelled by the exception that it causes.                                           */
                r->undo.endLine = r->numLines;
                break;
            }

            r->op.workingAddr += 2;
            disposition >>= 1;
            incAddr--;
        }

        r->undo.endLine = r->numLines;
    }
}
// ====================================================================================================
static void _cancelLast( struct RunTime *r )

/* ETMv3: The trace source has said that the most recently traced thing did not happen (IHI0014Q 7.5.2). */

{
    if ( !r->undo.valid )
    {
        /* Nothing has been reported since trace started that this could be about */
        _traceReport( V_DEBUG, "Cancel with nothing to cancel" );
        return;
    }

    if ( r->undo.exitLine >= 0 )
    {
        /* There has been a return from exception since the instruction. For an ARMv7-M processor it is the return */
        /* that is cancelled and the instruction that caused it stands (7.6.1). Where that leaves execution is not  */
        /* known; the exception that is doing this will return to wherever the cancelled return was going.         */
        _removeOPLines( r, r->undo.exitLine, r->undo.exitLine + 1 );
        r->undo.exitLine = -1;

        /* What is traced here is always an ARMv7-M processor, as is assumed for ETMv4 too */
        _traceReport( V_DEBUG, "Exception return cancelled" );
        return;
    }

    _traceReport( V_DEBUG, "Instruction at 0x%08x cancelled", r->undo.op.workingAddr );
    _removeOPLines( r, r->undo.firstLine, r->undo.endLine );
    r->op = r->undo.op;
    r->stackDepth = r->undo.stackDepth;
    r->stackDelPending = r->undo.stackDelPending;
    memcpy( r->callStack, r->undo.callStack, sizeof( r->callStack ) );
    r->flowLostReported = false;
    r->undo.valid = false;
}

// ====================================================================================================
static void _traceCB( void *d )

/* Callback function for when valid TRACE decode is detected */

{
    struct RunTime *r = ( struct RunTime * )d;
    struct TRACECPUState *cpu = TRACECPUState( &r->i );
    uint64_t incAddr = 0;
    uint64_t disposition;
    uint32_t targetAddr = 0; /* MTB linear runs are 32-bit. */
    bool linearRun = false;
    bool qEvent = TRACEStateChanged( &r->i, EV_CH_Q );
    bool exReturn = TRACEStateChanged( &r->i, EV_CH_EXRETURN );

    /* 1: Report anything that does not affect the flow */
    /* =============================================== */
    _reportNonflowEvents( r );

    /* The symbolizer and disassembler currently accept 32-bit addresses only.
     * Do not silently truncate a 64-bit ETMv4 address into that interface. */
    if ( cpu->addr != ADDRESS_UNKNOWN && cpu->addr > UINT32_MAX &&
            ( ( r->i.cpu.changeRecord & ( UINT64_C( 1 ) << EV_CH_ADDRESS ) ) ||
              ( r->i.cpu.changeRecord & ( UINT64_C( 1 ) << EV_CH_EX_ENTRY ) ) || qEvent ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT,
                           "========== Trace address 0x%016" PRIx64
                           " is outside the 32-bit symbolizer range ==========",
                           cpu->addr );
        TRACEStateChanged( &r->i, EV_CH_ADDRESS );
        TRACEStateChanged( &r->i, EV_CH_ENATOMS );
        TRACEStateChanged( &r->i, EV_CH_EX_ENTRY );
        TRACEStateChanged( &r->i, EV_CH_Q );
        return;
    }

    if ( qEvent )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT,
                           cpu->qUnknown ? "(Q element: instruction count UNKNOWN)" :
                           "(Q element: %" PRIu64 " instructions; branch outcomes unknown)",
                           cpu->qCount );
    }

    if ( exReturn )
    {
        _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Exception Exit ==========" );
    }

    /* 2: Deal with exception entry */
    /* ============================ */
    if ( ( r->i.protocol == TRACE_PROT_ETM35 ) && TRACEStateChanged( &r->i, EV_CH_CANCELLED ) )
    {
        /* This can be so with no exception too, for an instruction that was paused and is to be resumed */
        _cancelLast( r );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_RESUME ) )
    {
        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "(Instruction to be resumed, %d)", cpu->resume );
    }

    if ( TRACEStateChanged( &r->i, EV_CH_EX_ENTRY ) )
    {
        switch ( r->options->traceProt )
        {
            case TRACE_PROT_ETM35:
                {
                    char exName[20];
                    const char *name = TRACEExceptionNameM( cpu->exception, exName, sizeof( exName ) );

                    /* The address in the packet is where the handler is. Where it will return to is not in the trace; it is */
                    /* wherever execution had got to, if that is known. It is not known after a return whose destination the */
                    /* trace source had not yet given, such as when one handler is entered straight from the end of another. */
                    if ( ( r->op.workingAddr != ( uint32_t )NO_DESTADDRESS ) && ( !r->stackDelPending ) )
                    {
                        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Exception Entry (%d (%s) at 0x%08x return to 0x%08x ) ==========",
                                           cpu->exception, name, r->op.workingAddr, r->op.workingAddr );
                    }
                    else if ( r->exitNoAddr )
                    {
                        /* Straight from the end of one handler into another, without going back to what was interrupted. */
                        /* This is given the same way as ETMv4 trace sources give it.                                       */
                        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Exception Entry (%d (%s) at 0x%08x return to 0x%08x ) ==========",
                                           cpu->exception, name, EXC_TAILCHAINED, EXC_TAILCHAINED );
                    }
                    else
                    {
                        _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Exception Entry (%d (%s), return address not known) ==========",
                                           cpu->exception, name );
                    }

                    /* Whatever was reported before this is now beyond being cancelled */
                    r->undo.valid = false;
                    break;
                }

            case TRACE_PROT_MTB:
                _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Exception Entry ==========" );
                break;


            case TRACE_PROT_ETM4:

                /* The address in the packet is the preferred return address. If it also arrives as an Address   */
                /* element (EE=10) it is the target of the last flow change too, with nothing executed since.    */
                bool addressElement = TRACEStateChanged( &r->i, EV_CH_ADDRESS );

                if ( cpu->addr == ADDRESS_UNKNOWN )
                {
                    _traceReport( V_DEBUG, "Exception occurred without return address specification" );
                }
                else
                {
                    char exName[20];

                    if ( addressElement )
                    {
                        /* An explicit address means any return stack candidate was not used */
                        r->stackDelPending = false;
                        r->op.workingAddr = ( uint32_t )cpu->addr;
                    }
                    else
                    {
                        /* No address, so if there was a return stack candidate in play then it was good */
                        if ( ( r->stackDelPending ) && ( r->stackDepth ) )
                        {
                            r->stackDepth--;
                        }

                        r->stackDelPending = false;

                        /* Atoms only take us as far as the last branch. Anything between there and the preferred return */
                        /* address was executed before the exception was taken, so account for it now.                  */
                        if ( ( r->op.workingAddr != ( uint32_t )NO_DESTADDRESS ) && ( cpu->addr > r->op.workingAddr ) &&
                                ( cpu->addr - r->op.workingAddr <= MAX_EXCEPTION_RUN ) )
                        {
                            _runInstructions( r, 0, 0, false, true, ( uint32_t )cpu->addr );
                        }
                    }

                    _appendToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Exception Entry (%d (%s) at 0x%08x return to 0x%08" PRIx64 " ) ==========",
                                       cpu->exception, TRACEExceptionNameETM4M( cpu->exception, exName, sizeof( exName ) ), r->op.workingAddr, cpu->addr );

                    /* Exceptions do not go onto the return stack, the address we come back to is always given explicitly */
                }

                break;

            default:
                _traceReport( V_DEBUG, "Unrecognised trace protocol in exception handler" );
                break;
        }
    }


    /* 3: Collect flow affecting changes introduced by this event */
    /* ========================================================== */
    if ( TRACEStateChanged( &r->i, EV_CH_ADDRESS ) )
    {
        /* Make debug report if calculated and reported addresses differ. This is most useful for testing when exhaustive  */
        /* address reporting is switched on. It will give 'false positives' for uncalculable instructions (such as bx lr)   */
        /* but it is a useful check that the jump decoder is working correctly.                                           */

        if ( r->options->traceProt != TRACE_PROT_MTB )
        {
            _traceReport( V_DEBUG, "%sCommanded CPU Address change (Was:0x%08x Commanded:0x%08" PRIx64 ")" EOL,
                          ( r->op.workingAddr == cpu->addr ) ? "" : "***INCONSISTENT*** ", r->op.workingAddr, cpu->addr );
        }

        /* Return Stack: If we had a stack deletion pending because of a candidate match, it was not one, so abort */
        if ( r->stackDelPending )
        {
            _traceReport( V_DEBUG, "Stack delete aborted" );
        }

        r->stackDelPending = false;
        r->exitNoAddr = false;
        /* Whatever the state was, this is an explicit setting of an address, so we need to respect it */
        r->op.workingAddr = ( uint32_t )cpu->addr;
    }
    else if ( r->stackDelPending )
    {
        if ( exReturn )
        {
            /* A return from exception never matches the return stack, its destination address will be along shortly */
            _traceReport( V_DEBUG, "Stack delete aborted" );
            r->stackDelPending = false;
        }
        else if ( qEvent || ( r->i.cpu.changeRecord & ( UINT64_C( 1 ) << EV_CH_ENATOMS ) ) || ( r->i.cpu.changeRecord & ( UINT64_C( 1 ) << EV_CH_LINEAR ) ) )
        {
            /* Return Stack: Flow has moved on with no address given, so the candidate match was good. Commit it. */
            if ( r->stackDepth )
            {
                r->stackDepth--;
                _traceReport( V_DEBUG, "Stack delete comitted" );
            }

            r->stackDelPending = false;
        }

        /* ...anything else has no bearing on the flow, so the decision stays pending */
    }

    if ( TRACEStateChanged( &r->i, EV_CH_LINEAR ) )
    {
        /* MTB-Specific mechanism: Execute instructions from the marked starting location to the indicated finishing one */
        /* Disposition is all 1's because every instruction is executed.                                                 */
        r->op.workingAddr = ( uint32_t )cpu->addr;
        targetAddr        = ( uint32_t )cpu->toAddr;
        linearRun         = true;
        disposition       = 0xffffffff;
        _traceReport( V_DEBUG, "Linear run 0x%08" PRIx64 " to 0x%08" PRIx64 EOL,
                      cpu->addr, cpu->toAddr );
    }

    if ( qEvent )
    {
        /* Q does not provide per-instruction branch dispositions.  The
         * following Address element, when present, is handled above. */
        incAddr = 0;
        TRACEStateChanged( &r->i, EV_CH_ENATOMS );
    }
    else if ( TRACEStateChanged( &r->i, EV_CH_ENATOMS ) )
    {
        /* Atoms represent instruction steps...some of which will have been executed, some stepped over. The number of steps is the   */
        /* total of the eatoms (executed) and natoms (not executed) and the disposition bitfield shows if each individual instruction */
        /* was executed or not. For ETM3 each 'run' of instructions is a single instruction with the disposition bit telling you if   */
        /* it was executed or not. For ETM4 each 'run' of instructions is from the current address to the next possible change of     */
        /* program flow (and which point the disposition bit tells you if that jump was taken or not).                                */
        incAddr = cpu->eatoms + cpu->natoms;
        disposition = cpu->disposition;

        if ( ( r->i.protocol != TRACE_PROT_MTB ) && ( r->op.workingAddr == ( uint32_t )NO_DESTADDRESS ) )
        {
            /* Atoms that arrive when there is no address to apply them to cannot be placed. This is what happens after  */
            /* a return that we have no destination for, and that the trace source did not give one for either (for    */
            /* example because the matching call was made from code that we do not have). Say so, once, and do not     */
            /* guess.                                                                                                  */
            _traceReport( V_DEBUG, "Atoms received with no known address, ignored" );

            if ( !r->flowLostReported )
            {
                _appendRefToOPBuffer( r, NULL, r->op.currentLine, LT_EVENT, "========== Flow not known until next address ==========" );
                r->flowLostReported = true;
            }

            incAddr = 0;
        }
        else
        {
            r->flowLostReported = false;
        }
    }

    /* 4: Execute the flow instructions */
    /* ================================ */
    _runInstructions( r, incAddr, disposition, linearRun, false, targetAddr );
}

// ====================================================================================================
static bool _dumpBuffer( struct RunTime *r )

/* Dump received data buffer into text buffer */

{
    _flushBuffer( r );

    if ( !symbolSetValid( r->s ) )
    {
        symbolDelete( r->s );

        if ( !( r->s = symbolAcquire( r->options->elffile, true, true ) ) )
        {
            genericsReport( V_ERROR, "Elf file or symbols in it not found" EOL );
            return false;
        }

        r->s->wfxIsBranch = r->options->wfxIsBranch;
        genericsReport( V_DEBUG, "Loaded %s" EOL, r->options->elffile );
    }

    /* Pump the received messages through the TRACE decoder, it will callback to _traceCB with complete sentences */
    int bytesAvailable = ( ( r->wp + r->options->buflen ) - r->rp ) % r->options->buflen;

    /* If we started wrapping (i.e. the rx ring buffer got full) then any guesses about sync status are invalid */
    if ( ( bytesAvailable == r->options->buflen - 1 ) && ( !r->singleShot ) )
    {
        TRACEDecoderForceSync( &r->i, false );
    }

    if ( r->wp >= r->rp )
    {
        /* Buffer is not wrapped, so the data are in a single contiguous run */
        TRACEDecoderPump( &r->i, &r->pmBuffer[r->rp], r->wp - r->rp, _traceCB, r );
    }
    else
    {
        /* Buffer is wrapped, submit both parts; from the read pointer to the end, then from the start to the write pointer */
        TRACEDecoderPump( &r->i, &r->pmBuffer[r->rp], r->options->buflen - r->rp, _traceCB, r );
        TRACEDecoderPump( &r->i, &r->pmBuffer[0], r->wp, _traceCB, r );
    }

    /* That is all there is, so anything still waiting to be confirmed by the trace source is not going to be */
    TRACEDecoderFlush( &r->i, _traceCB, r );

    /* Submit this constructed buffer for display */
    if ( r->sio )
    {
        SIOsetOutputBuffer( r->sio, r->numLines, r->numLines - 1, &r->opText, false );
    }

    return true;
}
// ====================================================================================================
static struct symbolLineStore *_fileAndLine( struct RunTime *r, uint32_t i )

{
    /* Search backwards from current position in buffer until we find a line a line record attached */
    /* (b) a filename which contains this line. */

    while ( ( i ) &&
            ( ( ( ( r->opText[i].lt != LT_SOURCE ) && ( r->opText[i].lt != LT_ASSEMBLY ) ) || r->opText[i].dat == NULL ) ) )
    {
        i--;
    }

    if ( !i || !r->opText[i].dat )
    {
        i = SIOgetCurrentLineno( r->sio );

        while ( ( i ) &&
                ( ( ( ( r->opText[i].lt != LT_SOURCE ) && ( r->opText[i].lt != LT_ASSEMBLY ) ) || r->opText[i].dat == NULL ) ) )
        {
            i++;
        }
    }

    return ( struct symbolLineStore * )( ( i < r->numLines ) ? r->opText[i].dat : NULL );
}
// ====================================================================================================
static void _mapFileBuffer( struct RunTime *r, int lineno, int filenameIndex )

/* Map filename records into buffer */

{
    /* Get line reference from current buffer */
    assert( r->fileopText == NULL );
    assert( r->filenumLines == 0 );
    unsigned int index = 0;
    const char *c;

    r->filenumLines = 0;

    while ( ( c = symbolSource( r->s, filenameIndex, index++ ) ) )
    {
        r->fileopText = ( struct sioline * )realloc( r->fileopText, ( sizeof( struct sioline ) ) * ( r->filenumLines + 1 ) );

        /* This line removes the 'const', but we know to not mess with this line */
        r->fileopText[r->filenumLines].buffer = ( char * )c;
        r->fileopText[r->filenumLines].dat    = NULL;
        r->fileopText[r->filenumLines].lt     = LT_MU_SOURCE;
        r->fileopText[r->filenumLines].isRef  = true;
        r->fileopText[r->filenumLines].line   = r->filenumLines + 1;
        r->filenumLines++;
    }

    SIOsetOutputBuffer( r->sio, r->filenumLines, lineno - 1, &r->fileopText, true );
    r->diving = true;
}
// ====================================================================================================
static void _doFileDive( struct RunTime *r )

/* Do actions required to get file contents to dive into */

{
    static struct symbolLineStore *l;

    if ( ( r->diving ) || ( !r->numLines ) || ( !r->held ) )
    {
        return;
    }

    /* There should be no file read in at the moment */
    assert( !r->fileopText );
    assert( !r->filenumLines );

    if ( !( l = _fileAndLine( r, SIOgetCurrentLineno( r->sio ) ) ) )
    {
        SIOalert( r->sio, "Couldn't get filename/line" );
        return;
    }

    /* Cache the line in this file in case we need it later */
    r->lineNum = SIOgetCurrentLineno( r->sio );

    _mapFileBuffer( r,  l->startline, l->filename );
}
// ====================================================================================================
static void _doFilesurface( struct RunTime *r )

/* Come back out of a file we're diving into */

{
    if ( !r->diving )
    {
        return;
    }

    /* Buffer is a ref so we don't need to delete it, just remove the index */
    free( r->fileopText );
    r->fileopText = NULL;
    r->filenumLines = 0;
    r->diving = false;

    SIOsetOutputBuffer( r->sio, r->numLines, r->numLines - 1, &r->opText, false );
    SIOsetCurrentLineno( r->sio, r->lineNum );
}
// ====================================================================================================
static void _writeReport( struct RunTime *r, FILE *f, bool includeDebug )

/* Write the processed output buffer to file */

{
    char fn[SCRATCH_STRING_LEN];
    uint32_t w;
    char *p;

    w = 0;

    while ( w != r->numLines )
    {
        p = r->opText[w].buffer;

        /* Skip blank and debug lines unless specifically told to include them */
        if ( !p || ( ( r->opText[w].lt == LT_DEBUG ) && ( !includeDebug ) ) )
        {
            w++;
            continue;
        }

        if ( ( r->opText[w].lt == LT_SOURCE ) || ( r->opText[w].lt == LT_MU_SOURCE ) )
        {
            /* Need a line number on this */
            fwrite( fn, sprintf( fn, "%5d ", r->opText[w].line ), 1, f );
        }

        if ( r->opText[w].lt == LT_NASSEMBLY )
        {
            /* This is an _unexecuted_ assembly line, need to mark it */
            fwrite( "(**", 3, 1, f );
        }

        /* Search forward for a NL or 0, both are EOL for this purpose */
        while ( ( *p ) && ( *p != '\n' ) && ( *p != '\r' ) )
        {
            p++;
        }

        fwrite( r->opText[w].buffer, p - r->opText[w].buffer, 1, f );

        if ( r->opText[w].lt == LT_NASSEMBLY )
        {
            /* This is an _unexecuted_ assembly line, need to mark it */
            fwrite( " **)", 4, 1, f );
        }

        fwrite( EOL, strlen( EOL ), 1, f );
        w++;
    }
}
// ====================================================================================================
static int _headless( struct RunTime *r, struct Stream *stream )

/* Non-interactive operation; decode the whole of the input file, write the report, and leave */

{
    struct timeval tv;
    FILE *f;

    while ( stream )
    {
        tv.tv_sec = 0;
        tv.tv_usec = 10000;
        r->rawBlock.fillLevel = 0;
        enum ReceiveResult result = stream->receive( stream, r->rawBlock.buffer, TRANSFER_SIZE, &tv, ( size_t * )&r->rawBlock.fillLevel );

        if ( r->rawBlock.fillLevel > 0 )
        {
            if ( PROT_OFLOW == r->options->commProt )
            {
                OFLOWPump( &r->c, r->rawBlock.buffer, r->rawBlock.fillLevel, _OFLOWpacketRxed, r );
            }
            else
            {
                _processBlock( r );
            }
        }

        if ( ( result != RECEIVE_RESULT_OK ) || ( r->rawBlock.fillLevel <= 0 ) )
        {
            break;
        }
    }

    if ( !_dumpBuffer( r ) )
    {
        return -1;
    }

    f = fopen( r->options->reportFile, "wb" );

    if ( !f )
    {
        genericsReport( V_ERROR, "Could not open report file %s" EOL, r->options->reportFile );
        return -1;
    }

    _writeReport( r, f, r->options->withDebugText );
    fclose( f );
    genericsReport( V_INFO, "Wrote %d lines to %s" EOL, r->numLines, r->options->reportFile );
    return OK;
}
// ====================================================================================================
static void _doSave( struct RunTime *r, bool includeDebug )

/* Save buffer in both raw and processed formats */

{
    FILE *f;
    char fn[SCRATCH_STRING_LEN];
    uint32_t w;

    snprintf( fn, SCRATCH_STRING_LEN, "%s.trace", SIOgetSaveFilename( r->sio ) );
    f = fopen( fn, "wb" );

    if ( !f )
    {
        SIOalert( r->sio, "Save Trace Failed" );
        return;
    }

    w = r->rp;

    while ( w != r->wp )
    {
        fwrite( &r->pmBuffer[w], 1, 1, f );
        w = ( w + 1 ) % r->options->buflen;
    }

    fclose( f );

    snprintf( fn, SCRATCH_STRING_LEN, "%s.report", SIOgetSaveFilename( r->sio ) );
    f = fopen( fn, "wb" );

    if ( !f )
    {
        SIOalert( r->sio, "Save Report Failed" );
        return;
    }

    _writeReport( r, f, includeDebug );

    fclose( f );

    SIOalert( r->sio, "Save Complete" );
}
// ====================================================================================================
static void _doExit( void )

/* Perform any explicit exit functions */

{
    _r.ending = true;
    /* Give them a bit of time, then we're leaving anyway */
    usleep( 200 );

    if ( _r.sio )
    {
        SIOterminate( _r.sio );
    }
}

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Publicly available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
int main( int argc, char *argv[] )

{
    int32_t lastTTime, lastTSTime, lastHTime;
    struct Stream *stream = NULL;       /* Stream that we are collecting data from */
    struct timeval tv;
    enum SIOEvent s;

    /* Have a basic name and search string set up */
    _r.progName = genericsBasename( argv[0] );

    /* This is set here to avoid huge .data section in startup image */
    _r.options = &_options;

    if ( !_processOptions( argc, argv, &_r ) )
    {
        /* processOptions generates its own error messages */
        genericsExit( -1, "" EOL );
    }

    genericsScreenHandling( !_r.options->mono );

    /* Make sure any cleanup happens at the end */
    atexit( _doExit );

    if ( _r.options->file != NULL )
    {
        if ( NULL == ( stream = streamCreateFile( _r.options->file ) ) )
        {
            genericsExit( V_ERROR, "File not found" EOL );
            _r.ending = true;
        }
    }

    /* Check we've got _some_ symbols to start from */
    _r.s = symbolAcquire( _r.options->elffile, true, true );

    if ( !_r.s )
    {
        genericsReport( V_ERROR, "Elf file or symbols in it not found" EOL );
        return -1;
    }

    _r.s->wfxIsBranch = _r.options->wfxIsBranch;
    genericsReport( V_DEBUG, "Loaded %s" EOL, _r.options->elffile );

    /* This ensures the atexit gets called */
    if ( SIG_ERR == signal( SIGINT, _intHandler ) )
    {
        genericsExit( -1, "Failed to establish Int handler" EOL );
    }

    /* Fill in a time to start from */
    lastHTime = lastTTime = lastTSTime = genericsTimestampmS();


#if !defined( WIN32 )

    /* Don't kill a sub-process when any reader or writer evaporates */
    if ( SIG_ERR == signal( SIGPIPE, SIG_IGN ) )
    {
        genericsExit( -1, "Failed to ignore SIGPIPEs" EOL );
    }

#endif

    if ( _r.options->reportFile )
    {
        /* Non-interactive, so make sure the whole of the file will fit into the buffer */
        struct stat st;

        if ( ( 0 == stat( _r.options->file, &st ) ) && ( st.st_size >= _r.options->buflen ) )
        {
            _r.options->buflen = st.st_size + 2;
        }
    }

    /* Create the buffer memory */
    _r.pmBuffer = ( uint8_t * )calloc( 1, _r.options->buflen );

    TRACEDecoderInit( &_r.i, _r.options->traceProt, !( _r.options->noAltAddr ), _traceReport );

    /* Everything that this can disassemble is M profile */
    TRACEDecoderSetSpeculation( &_r.i, _r.options->specDepth, true );

    OFLOWInit( &_r.c );

    if ( _r.options->reportFile )
    {
        /* Non-interactive operation, no screen handling needed */
        int ret = _headless( &_r, stream );

        if ( stream )
        {
            stream->close( stream );
            free( stream );
        }

        symbolDelete( _r.s );
        return ret;
    }

    /* Create a screen and interaction handler */
    _r.sio = SIOsetup( _r.progName, _r.options->elffile, ( _r.options->file != NULL ) );

    /* Put a record of the protocol in use on screen */
    SIOtagText( _r.sio, TRACEDecodeGetProtocolName( _r.options->traceProt ) );

    while ( !_r.ending )
    {
        if ( NULL == _r.options->file )
        {
            /* Keep trying to open a network connection at half second intervals */
            while ( 1 )
            {
                stream = streamCreateSocket( _r.options->server, _r.options->port + ( ( PROT_OFLOW != _r.options->commProt ) ? 1 : 0 ) );

                if ( stream )
                {
                    break;
                }

                /* This can happen when the feeder has gone missing... */
                SIOalert( _r.sio, "No connection" );

                if ( SIOHandler( _r.sio, true, 0, _r.options->withDebugText ) == SIO_EV_QUIT )
                {
                    _r.ending = true;
                    break;
                }

                usleep( 1000000 );
            }
        }

        /* ----------------------------------------------------------------------------- */
        /* This is the main active loop...only break out of this when ending or on error */
        /* ----------------------------------------------------------------------------- */
        while ( !_r.ending )
        {
            tv.tv_sec = 0;
            tv.tv_usec  = 10000;

            if ( stream )
            {
                /* We always read the data, even if we're held, to keep the socket alive */
                enum ReceiveResult result = stream->receive( stream, _r.rawBlock.buffer, TRANSFER_SIZE, &tv, ( size_t * )&_r.rawBlock.fillLevel );

                /* Try to re-establish socket if there was an error */
                if ( result == RECEIVE_RESULT_ERROR )
                {
                    break;
                }

                if ( ( ( result == RECEIVE_RESULT_EOF ) || ( _r.rawBlock.fillLevel <= 0 ) ) && _r.options->file )
                {
                    /* Read from file is complete, remove it */
                    stream->close( stream );
                    free( stream );

                    stream = NULL;
                }
            }
            else
            {
                /* No point in checking for keypresses _too_ often! */
                usleep( TICK_TIME_MS * 100 );
            }

            if ( !_r.held )
            {
                /* Pump all of the data through the protocol handler */

                if ( PROT_OFLOW == _r.options->commProt )
                {
                    OFLOWPump( &_r.c, _r.rawBlock.buffer, _r.rawBlock.fillLevel, _OFLOWpacketRxed, &_r );
                }
                else
                {
                    _processBlock( &_r );
                }
            }

            /* Update the outputs and deal with any keys that made it up this high */
            /* =================================================================== */
            switch ( ( s = SIOHandler( _r.sio, ( genericsTimestampmS() - lastTTime ) > TICK_TIME_MS, _r.oldTotalIntervalBytes, _r.options->withDebugText ) ) )
            {
                case SIO_EV_HOLD:  // ----------------- Request for Hold Start/Stop -------------------------------------
                    if ( !_r.options->file )
                    {
                        _r.held = !_r.held;

                        if ( !_r.held )
                        {
                            _r.wp = _r.rp = 0;

                            if ( _r.diving )
                            {
                                _doFilesurface( &_r );
                            }

                            _flushBuffer( &_r );
                        }

                        /* Flag held status to the UI */
                        SIOheld( _r.sio, _r.held );
                    }

                    break;

                case SIO_EV_PREV:
                case SIO_EV_NEXT: // ----------------- Request for next/prev execution line -----------------------------
                    if ( !_r.diving )
                    {
                        int32_t l = SIOgetCurrentLineno( _r.sio );

                        if ( ( ( s == SIO_EV_PREV ) && ( !l ) ) || ( ( s == SIO_EV_NEXT ) && ( l >= _r.numLines - 1 ) ) )
                        {
                            break;
                        }

                        /* In a regular window, scroll back looking for an earlier assembly instruction */
                        do
                        {
                            l += s == SIO_EV_PREV ? -1 : 1;
                        }
                        while ( l && ( l < _r.numLines - 1 ) && ( ( _r.opText[l].lt != LT_ASSEMBLY ) ) );

                        if ( l )
                        {
                            SIOsetCurrentLineno( _r.sio, l );
                            SIOrequestRefresh( _r.sio );
                        }
                        else
                        {
                            SIObeep();
                        }
                    }
                    else
                    {
                        /* In a diving window, situation is slightly more complicated */
                        int32_t l = _r.lineNum;
                        struct symbolLineStore *oldLine = _fileAndLine( &_r, l );

                        if ( ( ( s == SIO_EV_PREV ) && ( !l ) ) || ( ( s == SIO_EV_NEXT ) && ( l >= _r.numLines - 1 ) ) )
                        {
                            break;
                        }

                        /* Search for different _source_line_ to the one we started from */
                        do
                        {
                            l += s == SIO_EV_PREV ? -1 : 1;
                        }
                        while ( l && ( l < _r.numLines - 1 ) && ( ( _r.opText[l].lt != LT_SOURCE ) ) );

                        if ( l )
                        {
                            if ( oldLine->filename == _fileAndLine( &_r, l )->filename )
                            {
                                /* We are still in the same file, so only the line number to change */
                                _r.lineNum = l;
                                SIOsetCurrentLineno( _r.sio, _fileAndLine( &_r, l )->startline - 1 );
                                SIOrequestRefresh( _r.sio );
                            }
                            else
                            {
                                /* We have changed diving file, surface and enter the new one */
                                _r.lineNum = l;
                                _doFilesurface( &_r );
                                _doFileDive( &_r );
                                SIOrequestRefresh( _r.sio );
                            }
                        }
                        else
                        {
                            SIObeep();
                        }

                    }

                    break;

                case SIO_EV_SAVE: // ------------------ Request for file save -------------------------------------------
                    if ( !_r.options->file )
                    {
                        _doSave( &_r, false );
                    }

                    break;

                case SIO_EV_DIVE: // -------------------- Request for dive into source file -----------------------------
                    _doFileDive( &_r );
                    break;

                case SIO_EV_FOPEN: // ------------------- Request for file open -----------------------------------------
                    if ( _r.options->openFileCL )
                    {
                        //                        _doFileOpen( &_r, false );
                    }

                    break;

                case SIO_EV_SURFACE: // --------------------- Request for file surface ----------------------------------
                    _doFilesurface( &_r );
                    break;

                case SIO_EV_QUIT: // ------------------------- Request to exit ------------------------------------------
                    _r.ending = true;
                    break;

                default:
                    break;
            }

            /* Deal with possible timeout on sampling, or if this is a read-from-file that is finished */
            if ( ( !_r.numLines )  &&
                    (
                                ( _r.options->file && !stream ) ||
                                ( ( ( genericsTimestampmS() - lastHTime ) > HANG_TIME_MS ) &&
                                  ( _r.newTotalBytes - _r.oldTotalHangBytes == 0 ) &&
                                  ( _r.wp != _r.rp ) )
                    )
               )
            {
                if ( !_dumpBuffer( &_r ) )
                {
                    /* Dumping the buffer failed, so give up */
                    _r.ending = true;
                }
                else
                {
                    _r.held = true;
                    SIOheld( _r.sio, _r.held );
                }
            }

            /* Update the intervals */
            if ( ( genericsTimestampmS() - lastHTime ) > HANG_TIME_MS )
            {
                _r.oldTotalHangBytes = _r.newTotalBytes;
                lastHTime = genericsTimestampmS();
            }

            if ( ( genericsTimestampmS() - lastTTime ) > TICK_TIME_MS )
            {
                lastTTime = genericsTimestampmS();
            }

            if ( ( genericsTimestampmS() - lastTSTime ) > INTERVAL_TIME_MS )
            {
                _r.oldTotalIntervalBytes = _r.newTotalBytes - _r.oldTotalBytes;
                _r.oldTotalBytes = _r.newTotalBytes;
                lastTSTime = genericsTimestampmS();
            }
        }

        /* ----------------------------------------------------------------------------- */
        /* End of main loop ... we get here because something forced us out              */
        /* ----------------------------------------------------------------------------- */

        if ( stream )
        {
            stream->close( stream );
            free( stream );

            stream = NULL;
        }

        if ( _r.options->file )
        {
            /* Don't keep re-reading the file if it is a file! */
            _r.held = true;
        }

        if ( _r.options->fileTerminate )
        {
            _r.ending = true;
        }
    }

    symbolDelete( _r.s );
    return OK;
}

// ====================================================================================================
