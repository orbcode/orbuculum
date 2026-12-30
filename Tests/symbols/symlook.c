/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Symbol lookup test tool
 * =======================
 *
 * Looks up addresses with the symbol module that orbtop, orbstat and orbprofile use, and prints what came back.
 *
 *   symlook <elffile> [demangle]
 *
 * Addresses are read from stdin, in hex, one to a line. For each there is a line of output with tabs between;
 *
 *   <address> <file> <function> <line> <size> <flags> <destination> <code>
 *
 * where flags are J for a jump, C for a call and R for a return (or - for none of them). If there is no code
 * at the address then the last four are replaced by 'nocode', and if nothing is known about the address at
 * all then everything after it is replaced by '-'.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "symbols.h"

int main( int argc, char *argv[] )

{
    struct SymbolSet *s = NULL;
    struct nameEntry n;
    char line[80];

    if ( argc < 2 )
    {
        fprintf( stderr, "Usage: %s <elffile> [demangle]\n", argv[0] );
        return 2;
    }

    if ( SYMBOL_OK != SymbolSetCreate( &s, argv[1], NULL, ( argc > 2 ) && ( !strcmp( argv[2], "demangle" ) ), true ) )
    {
        fprintf( stderr, "Could not read symbols from %s\n", argv[1] );
        return 1;
    }

    printf( "C\t%u\t%u\t%u\n", s->fileCount, s->functionCount, s->sourceCount );

    while ( fgets( line, sizeof( line ), stdin ) )
    {
        const uint32_t addr = strtoul( line, NULL, 16 );

        if ( !SymbolLookup( s, addr, &n ) )
        {
            printf( "%08x\t-\n", addr );
            continue;
        }

        printf( "%08x\t%s\t%s\t%u\t", addr, SymbolFilename( s, n.fileindex ), SymbolFunction( s, n.functionindex ), n.line );

        if ( ( n.assyLine == ASSY_NOT_FOUND ) || ( !n.assy ) )
        {
            printf( "nocode\n" );
        }
        else
        {
            const struct assyLineEntry *e = &n.assy[n.assyLine];

            printf( "%d\t%s%s%s%s\t%08x\t%08x\n", e->is4Byte ? 4 : 2, e->isJump ? "J" : "", e->isSubCall ? "C" : "", e->isReturn ? "R" : "",
                    ( e->isJump || e->isSubCall || e->isReturn ) ? "" : "-", e->jumpdest, e->codes );
        }
    }

    SymbolSetDelete( &s );
    return 0;
}
