/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Instruction classification dumper
 * =================================
 *
 * Test support for orbmortem. Runs the same disassembly and instruction classification code that
 * orbmortem uses for flow reconstruction (symbolDisassembleLine in loadelf.c) over a block of code
 * and prints what it decided for each instruction, so that it can be compared with a reference.
 *
 *   disclass raw <binfile> <base> <slot>   : Classify one instruction at the start of each slot
 *                                            sized region of a raw binary image loaded at base
 *   disclass elf <elffile> <start> <end>   : Walk the instructions in [start,end) of an elf file
 *   disclass sym <elffile>                 : Dump the function and line tables of an elf file
 *
 * Output for raw and elf is one line per instruction;
 *
 *   <address> <size> <flags> <destination> <text>
 *
 * where flags are J(ump) C(all) I(mmediate) R(eturn from exception) or - for none, and destination
 * is ffffffff if the instruction does not provide one.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "loadelf.h"

// ====================================================================================================
static void _report( struct symbol *s, symbolMemaddr addr, unsigned int *size )

{
    enum instructionClass ic;
    symbolMemaddr newaddr;
    char flags[8];
    char *f = flags;

    char *a = symbolDisassembleLine( s, &ic, addr, &newaddr );

    if ( !a )
    {
        printf( "%08x 0 ? ffffffff NO MEMORY\n", addr );
        *size = 2;
        return;
    }

    if ( ic & LE_IC_JUMP )
    {
        *f++ = 'J';
    }

    if ( ic & LE_IC_CALL )
    {
        *f++ = 'C';
    }

    if ( ic & LE_IC_IMMEDIATE )
    {
        *f++ = 'I';
    }

    if ( ic & LE_IC_IRET )
    {
        *f++ = 'R';
    }

    if ( f == flags )
    {
        *f++ = '-';
    }

    *f = 0;
    *size = ( ic & LE_IC_4BYTE ) ? 4 : 2;
    printf( "%08x %u %s %08x %s\n", addr, *size, flags, newaddr, a );
}
// ====================================================================================================
static int _raw( const char *filename, symbolMemaddr base, unsigned int slot )

{
    FILE *f = fopen( filename, "rb" );
    struct symbol *s = ( struct symbol * )calloc( 1, sizeof( struct symbol ) );
    long len;
    unsigned int size;

    if ( !f )
    {
        fprintf( stderr, "Cannot open %s\n", filename );
        return -1;
    }

    fseek( f, 0, SEEK_END );
    len = ftell( f );
    fseek( f, 0, SEEK_SET );

    s->mem = ( struct symbolMemoryStore * )calloc( 1, sizeof( struct symbolMemoryStore ) );
    s->nsect_mem = 1;
    s->mem[0].start = base;
    s->mem[0].len = len;
    s->mem[0].name = strdup( "raw" );
    /* Allocate exactly, so that any read off the end of the region is visible to a memory checker */
    s->mem[0].data = ( symbolMemptr )malloc( len );
    s->cachedSearchIndex = -1;
    s->fd = -1;

    if ( fread( s->mem[0].data, 1, len, f ) != ( size_t )len )
    {
        fprintf( stderr, "Short read on %s\n", filename );
        return -1;
    }

    fclose( f );

    for ( long o = 0; o < len; o += slot )
    {
        _report( s, base + o, &size );
    }

    return 0;
}
// ====================================================================================================
static int _elf( char *filename, symbolMemaddr start, symbolMemaddr end )

{
    struct symbol *s = symbolAcquire( filename, true, false );
    unsigned int size;

    if ( !s )
    {
        fprintf( stderr, "Cannot load %s\n", filename );
        return -1;
    }

    for ( symbolMemaddr a = start; a < end; a += size )
    {
        _report( s, a, &size );
    }

    symbolDelete( s );
    return 0;
}
// ====================================================================================================
static int _sym( char *filename )

{
    struct symbol *s = symbolAcquire( filename, true, false );
    struct symbolFunctionStore *f;
    struct symbolLineStore *l;

    if ( !s )
    {
        fprintf( stderr, "Cannot load %s\n", filename );
        return -1;
    }

    for ( unsigned int i = 0; ( f = symbolFunctionIndex( s, i ) ); i++ )
    {
        printf( "F %08x %08x %s %s %u\n", f->lowaddr, f->highaddr, f->funcname, symbolGetFilename( s, f->filename ), f->startline );
    }

    for ( unsigned int i = 0; ( l = symbolLineIndex( s, i ) ); i++ )
    {
        printf( "L %08x %08x %s %u %s\n", l->lowaddr, l->highaddr, symbolGetFilename( s, l->filename ), l->startline,
                l->function ? l->function->funcname : "-" );
    }

    /* Check that every address lookup agrees with the tables */
    for ( unsigned int i = 0; ( l = symbolLineIndex( s, i ) ); i++ )
    {
        for ( symbolMemaddr a = l->lowaddr; a < l->highaddr; a += 2 )
        {
            struct symbolLineStore *m = symbolLineAt( s, a );

            if ( m != l )
            {
                printf( "X %08x line lookup gives %08x..%08x, expected %08x..%08x\n", a, m ? m->lowaddr : 0, m ? m->highaddr : 0, l->lowaddr, l->highaddr );
            }
        }
    }

    symbolDelete( s );
    return 0;
}
// ====================================================================================================
int main( int argc, char *argv[] )

{
    if ( ( argc == 5 ) && ( !strcmp( argv[1], "raw" ) ) )
    {
        return _raw( argv[2], strtoul( argv[3], NULL, 0 ), strtoul( argv[4], NULL, 0 ) );
    }

    if ( ( argc == 5 ) && ( !strcmp( argv[1], "elf" ) ) )
    {
        return _elf( argv[2], strtoul( argv[3], NULL, 0 ), strtoul( argv[4], NULL, 0 ) );
    }

    if ( ( argc == 3 ) && ( !strcmp( argv[1], "sym" ) ) )
    {
        return _sym( argv[2] );
    }

    fprintf( stderr, "Usage: %s raw <binfile> <base> <slot> | elf <elffile> <start> <end> | sym <elffile>\n", argv[0] );
    return -2;
}
// ====================================================================================================
