/*
 * Decode an ETMv4 or ETMv3 trace with OpenCSD (the Arm/Linaro reference decoder) and write the
 * result in the same form as an orbmortem report, so that the orbmortem tests can be pointed at it.
 *
 * Takes orbmortem's own arguments; -e <elf> -f <trace> -o <report> [-p ETM] [-P ETM4|ETM3.5] (anything else ignored).
 * Trace is ORBFLOW unless -p ETM is given. -S <n> gives the maximum speculation depth (TRCIDR8) and -A says that an
 * ETMv3 source does not use the alternative branch packet encoding, both as they do for orbmortem.
 * The configuration of the trace source can be overridden from the environment;
 * ETMv4; OCSD_IDR0, OCSD_IDR1, OCSD_IDR2, OCSD_IDR8, OCSD_CONFIGR
 * ETMv3; OCSD_ETMIDR, OCSD_ETMCR, OCSD_ETMCCER
 * both;  OCSD_PROFILE (M, A or R), OCSD_ARCH (7 or 8).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <opencsd/c_api/opencsd_c_api.h>

#define MAXSEG 16
struct seg { uint32_t addr; uint32_t len; uint8_t *d; };
static struct seg _seg[MAXSEG];
static int _nseg;
static FILE *_out;
static bool _debug;
static bool _naccPending;           /* ETMv3; there was no code at an address, and it has yet to be said so */
static uint32_t _naccAddr;
static bool _v3;                    /* ETMv3; every instruction has a condition result, not only branches */

static uint8_t *_slurp( const char *fn, size_t *len )
{
    FILE *f = fopen( fn, "rb" );

    if ( !f )
    {
        fprintf( stderr, "Cannot open %s\n", fn );
        exit( 2 );
    }

    fseek( f, 0, SEEK_END );
    *len = ftell( f );
    fseek( f, 0, SEEK_SET );
    uint8_t *b = malloc( *len + 1 );

    if ( fread( b, 1, *len, f ) != *len )
    {
        exit( 2 );
    }

    fclose( f );
    return b;
}

static uint16_t _r16( const uint8_t *p )
{
    return p[0] | ( p[1] << 8 );
}
static uint32_t _r32( const uint8_t *p )
{
    return p[0] | ( p[1] << 8 ) | ( p[2] << 16 ) | ( ( uint32_t )p[3] << 24 );
}

static void _loadElf( const char *fn )
{
    size_t len;
    uint8_t *e = _slurp( fn, &len );

    if ( len < 52 || memcmp( e, "\177ELF\1\1", 6 ) )
    {
        fprintf( stderr, "Not a 32 bit little endian ELF\n" );
        exit( 2 );
    }

    /* Sections rather than segments; orbmortem works from allocated sections with contents */
    uint32_t shoff = _r32( e + 32 );
    uint16_t shentsize = _r16( e + 46 ), shnum = _r16( e + 48 );

    for ( int i = 0; i < shnum && _nseg < MAXSEG; i++ )
    {
        const uint8_t *s = e + shoff + i * shentsize;
        uint32_t type = _r32( s + 4 ), flags = _r32( s + 8 ), addr = _r32( s + 12 ), off = _r32( s + 16 ), size = _r32( s + 20 );

        if ( type == 1 && ( flags & 2 ) && ( flags & 4 ) && size )     /* PROGBITS, ALLOC, EXECINSTR */
        {
            _seg[_nseg].addr = addr;
            _seg[_nseg].len = size;
            _seg[_nseg].d = e + off;
            _nseg++;
        }
    }
}

static bool _code( uint32_t addr, uint16_t *hw )
{
    for ( int i = 0; i < _nseg; i++ )
    {
        if ( addr >= _seg[i].addr && addr + 2 <= _seg[i].addr + _seg[i].len )
        {
            *hw = _r16( _seg[i].d + ( addr - _seg[i].addr ) );
            return true;
        }
    }

    return false;
}

/* ORBFLOW; COBS framed, zero delimited. Each frame is tag, data, checksum. */
static uint8_t *_deframe( const uint8_t *in, size_t len, uint8_t tag, size_t *olen )
{
    uint8_t *out = malloc( len + 1 ), *frame = malloc( len + 1 );
    size_t o = 0, i = 0;

    while ( i < len )
    {
        size_t f = 0;
        bool bad = false;

        while ( i < len && in[i] )
        {
            uint8_t code = in[i++];

            for ( int k = 1; k < code; k++ )
            {
                if ( i >= len || !in[i] )
                {
                    bad = true;
                    break;
                }

                frame[f++] = in[i++];
            }

            if ( bad )
            {
                break;
            }

            if ( code != 0xff && i < len && in[i] )
            {
                frame[f++] = 0;
            }
        }

        while ( i < len && in[i] )
        {
            i++;
        }

        i++;

        if ( !bad && f >= 2 && frame[0] == tag )
        {
            uint8_t sum = 0;

            for ( size_t k = 0; k < f; k++ )
            {
                sum += frame[k];
            }

            if ( !sum )
            {
                memcpy( out + o, frame + 1, f - 2 );
                o += f - 2;
            }
        }
    }

    *olen = o;
    return out;
}

static void _range( uint32_t st, uint32_t en, bool lastExec, bool lastIsBranch )
{
    uint32_t a = st;

    while ( a < en )
    {
        uint16_t hw = 0, hw2 = 0;

        if ( !_code( a, &hw ) )
        {
            fprintf( _out, "%8x:\tASSEMBLY NOT FOUND\n", a );
            return;
        }

        bool wide = ( ( hw & 0xe000 ) == 0xe000 ) && ( hw & 0x1800 );
        uint32_t sz = wide ? 4 : 2;
        bool last = ( a + sz >= en );
        bool exec = !last || lastExec || ( !lastIsBranch && !_v3 );

        if ( wide )
        {
            _code( a + 2, &hw2 );
            fprintf( _out, "%s%08x:   %04x %04x   insn%s\n", exec ? "" : "(**", a, hw, hw2, exec ? "" : " **)" );
        }
        else
        {
            fprintf( _out, "%s%08x:   %04x        insn%s\n", exec ? "" : "(**", a, hw, exec ? "" : " **)" );
        }

        a += sz;
    }
}

static ocsd_datapath_resp_t _elem( const void *ctx, const ocsd_trc_index_t idx, const uint8_t id, const ocsd_generic_trace_elem *e )
{
    ( void )ctx;
    ( void )id;

    if ( _debug )
    {
        char b[512];
        ocsd_gen_elem_str( e, b, sizeof( b ) );
        fprintf( _out, "# %lu %s\n", ( unsigned long )idx, b );
    }

    if ( _naccPending )
    {
        /* ETMv3 traces a fetch that faults as an instruction, and then cancels it with the exception that it caused. */
        /* The library says that it has no code for the address when it gets the first of those, and does not say    */
        /* anything when it gets the second; so it was never there if an exception is what comes next.               */
        if ( e->elem_type != OCSD_GEN_TRC_ELEM_EXCEPTION )
        {
            fprintf( _out, "========== No code at this address, flow not known until next address ========== (0x%x)\n", _naccAddr );
        }

        _naccPending = false;
    }

    switch ( e->elem_type )
    {
        case OCSD_GEN_TRC_ELEM_TRACE_ON:
            if ( e->trace_on_reason == TRACE_ON_OVERFLOW )
            {
                fprintf( _out, "========== Trace Overflow, flow information lost ==========\n" );
            }

            fprintf( _out, "========== TRACE START EVENT ==========\n" );
            break;

        case OCSD_GEN_TRC_ELEM_NO_SYNC:
            if ( e->unsync_eot_info != UNSYNC_INIT_DECODER && e->unsync_eot_info != UNSYNC_OVERFLOW && e->unsync_eot_info != UNSYNC_DISCARD )
            {
                fprintf( _out, "========== Flow not known until next address ========== (decoder lost sync, reason %d)\n", e->unsync_eot_info );
            }

            break;

        case OCSD_GEN_TRC_ELEM_INSTR_RANGE:
            _range( ( uint32_t )e->st_addr, ( uint32_t )e->en_addr, e->last_instr_exec, e->last_i_type != OCSD_INSTR_OTHER );
            break;

        case OCSD_GEN_TRC_ELEM_I_RANGE_NOPATH:
            fprintf( _out, "========== Flow not known until next address ========== (%u instructions, 0x%x to 0x%x)\n", e->num_instr_range,
                     ( uint32_t )e->st_addr, ( uint32_t )e->en_addr );
            break;

        case OCSD_GEN_TRC_ELEM_ADDR_NACC:
            if ( _v3 )
            {
                _naccPending = true;
                _naccAddr = ( uint32_t )e->st_addr;
                break;
            }

            fprintf( _out, "========== No code at this address, flow not known until next address ========== (0x%x)\n", ( uint32_t )e->st_addr );
            break;

        case OCSD_GEN_TRC_ELEM_EXCEPTION:
            if ( _v3 )
            {
                /* The number is as it is in the packet (IHI0014Q Table 7-11, for an ARMv7-M processor), and there is no */
                /* return address in the protocol for the library to pass on.                                            */
                static const uint8_t number[0x18] = { 0, 17, 18, 19, 20, 21, 22, 23, 16, 6, 2, 11, 12, 4, 14, 15, 0, 1, 0, 3, 0, 5, 0, 0 };
                uint32_t n = e->exception_number;

                fprintf( _out, "========== Exception Entry (%u (ocsd), return address not known) ==========\n", ( n < 0x18 ) ? number[n] : n );
                break;
            }

            fprintf( _out, "========== Exception Entry (%u (ocsd) at 0x%x return to 0x%x ) ==========\n", e->exception_number,
                     e->excep_M_tail_chain ? 0xfffffffeu : ( uint32_t )e->en_addr, e->excep_M_tail_chain ? 0xfffffffeu : ( uint32_t )e->en_addr );
            break;

        case OCSD_GEN_TRC_ELEM_EXCEPTION_RET:
            fprintf( _out, "========== Exception Exit ==========\n" );
            break;

        case OCSD_GEN_TRC_ELEM_CYCLE_COUNT:
            fprintf( _out, "(Cycle Count +%u)\n", e->cycle_count );
            break;

        case OCSD_GEN_TRC_ELEM_TIMESTAMP:
            fprintf( _out, "*** Timestamp %llu\n", ( unsigned long long )e->timestamp );
            break;

        default:
            break;
    }

    return OCSD_RESP_CONT;
}

static uint32_t _env( const char *n, uint32_t d )
{
    const char *v = getenv( n );
    return v ? ( uint32_t )strtoul( v, NULL, 0 ) : d;
}

int main( int argc, char *argv[] )
{
    const char *elf = NULL, *trace = NULL, *report = NULL;
    bool raw = false;
    uint32_t specDepth = 0;
    bool noAltAddr = false;

    for ( int i = 1; i < argc; i++ )
    {
        if ( !strcmp( argv[i], "-e" ) && i + 1 < argc ) elf = argv[++i];
        else if ( !strcmp( argv[i], "-f" ) && i + 1 < argc ) trace = argv[++i];
        else if ( !strcmp( argv[i], "-o" ) && i + 1 < argc ) report = argv[++i];
        else if ( !strcmp( argv[i], "-p" ) && i + 1 < argc ) raw = !strcmp( argv[++i], "ETM" );
        else if ( !strcmp( argv[i], "-P" ) && i + 1 < argc ) _v3 = !strncmp( argv[++i], "ETM3", 4 );
        else if ( !strcmp( argv[i], "-A" ) ) noAltAddr = true;
        else if ( !strcmp( argv[i], "-S" ) && i + 1 < argc ) specDepth = ( uint32_t )strtoul( argv[++i], NULL, 0 );
    }

    if ( !elf || !trace || !report )
    {
        fprintf( stderr, "Need -e, -f and -o\n" );
        return 2;
    }

    _debug = getenv( "OCSD_DEBUG" ) != NULL;
    _loadElf( elf );
    size_t len;
    uint8_t *data = _slurp( trace, &len );

    if ( !raw )
    {
        data = _deframe( data, len, 2, &len );
    }

    _out = fopen( report, "w" );

    if ( !_out )
    {
        return 2;
    }

    ocsd_def_errlog_init( OCSD_ERR_SEV_INFO, 1 ); ocsd_def_errlog_config_output( getenv( "OCSD_DEBUG" ) ? C_API_MSGLOGOUT_FLG_STDERR : C_API_MSGLOGOUT_FLG_NONE, NULL );
    dcd_tree_handle_t h = ocsd_create_dcd_tree( OCSD_TRC_SRC_SINGLE, 0 );
    const char *prof = getenv( "OCSD_PROFILE" );
    ocsd_core_profile_t profile = ( !prof || *prof == 'M' ) ? profile_CortexM : ( *prof == 'R' ? profile_CortexR : profile_CortexA );
    ocsd_arch_version_t arch = _env( "OCSD_ARCH", 7 ) == 8 ? ARCH_V8 : ARCH_V7;
    unsigned char csid = 0;
    ocsd_err_t made;

    if ( _v3 )
    {
        /* Defaults are what a Cortex-M4 has */
        ocsd_etmv3_cfg cfg;
        memset( &cfg, 0, sizeof( cfg ) );
        cfg.reg_idr = _env( "OCSD_ETMIDR", 0x4114f250 );

        if ( noAltAddr )
        {
            /* Branch packets are in the original encoding, not the alternative one */
            cfg.reg_idr &= ~( 1u << 20 );
        }

        cfg.reg_ctrl = _env( "OCSD_ETMCR", 0x00000800 );
        cfg.reg_ccer = _env( "OCSD_ETMCCER", 0x18541800 );
        cfg.reg_trc_id = 0x10;
        cfg.core_prof = profile;
        cfg.arch_ver = arch;
        made = ocsd_dt_create_decoder( h, OCSD_BUILTIN_DCD_ETMV3, OCSD_CREATE_FLG_FULL_DECODER, &cfg, &csid );
    }
    else
    {
        ocsd_etmv4_cfg cfg;
        memset( &cfg, 0, sizeof( cfg ) );
        cfg.reg_idr0 = _env( "OCSD_IDR0", 0x080006e1 );
        cfg.reg_idr1 = _env( "OCSD_IDR1", 0x4100f401 );
        cfg.reg_idr2 = _env( "OCSD_IDR2", 0x00000004 );
        cfg.reg_idr8 = _env( "OCSD_IDR8", specDepth );
        cfg.reg_configr = _env( "OCSD_CONFIGR", 0x1801 );
        cfg.reg_traceidr = 0x10;
        cfg.core_prof = profile;
        cfg.arch_ver = arch;
        made = ocsd_dt_create_decoder( h, OCSD_BUILTIN_DCD_ETMV4I, OCSD_CREATE_FLG_FULL_DECODER, &cfg, &csid );
    }

    if ( made != OCSD_OK )
    {
        fprintf( stderr, "Could not create decoder\n" );
        return 2;
    }

    for ( int i = 0; i < _nseg; i++ )
    {
        ocsd_dt_add_buffer_mem_acc( h, _seg[i].addr, OCSD_MEM_SPACE_ANY, _seg[i].d, _seg[i].len );
    }

    ocsd_dt_set_gen_elem_outfn( h, _elem, NULL );
    if ( getenv( "OCSD_PKTS" ) ) ocsd_dt_set_pkt_protocol_printer( h, csid, 1 );

    size_t done = 0;
    int rc = 0;

    while ( done < len )
    {
        uint32_t used = 0;
        ocsd_datapath_resp_t r = ocsd_dt_process_data( h, OCSD_OP_DATA, done, ( uint32_t )( len - done ), data + done, &used );
        done += used;

        if ( OCSD_DATA_RESP_IS_WAIT( r ) )
        {
            r = ocsd_dt_process_data( h, OCSD_OP_FLUSH, 0, 0, NULL, NULL );
        }

        if ( OCSD_DATA_RESP_IS_FATAL( r ) )
        {
            char msg[512];
            ocsd_trc_index_t ix;
            uint8_t ch;
            ocsd_get_last_err( &ix, &ch, msg, sizeof( msg ) );
            fprintf( _out, "# FATAL at %lu: %s\n", ( unsigned long )ix, msg );
            rc = 0;         /* What was decoded up to here still stands, as it does for orbmortem */
            break;
        }

        if ( !used && !OCSD_DATA_RESP_IS_WAIT( r ) )
        {
            break;
        }
    }

    ocsd_dt_process_data( h, OCSD_OP_EOT, 0, 0, NULL, NULL );
    ocsd_destroy_dcd_tree( h );
    fclose( _out );
    return rc;
}
