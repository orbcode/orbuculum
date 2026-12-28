
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include "generics.h"

#define BLOCKSIZE    (65536)
#define MAX_LINE_LEN (4095)

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Externally Available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================

#if defined(WIN32)

char *readsourcefile( char *path, size_t *l )
{
    *l = 0;
    FILE *f = fopen( path, "r" );

    if ( f == NULL )
    {
        return NULL;
    }

    char *retBuffer = ( char * )malloc( BLOCKSIZE );

    size_t insize = fread( retBuffer, 1, BLOCKSIZE, f );
    *l = insize;

    while ( !feof( f ) )
    {
        retBuffer = ( char * )realloc( retBuffer, *l + BLOCKSIZE );

        if ( !retBuffer )
        {
            genericsExit( -1, "Out of memory" EOL );
        }

        insize = fread( &retBuffer[*l], 1, BLOCKSIZE, f );
        *l += insize;
    }

    fclose( f );

    retBuffer = ( char * )realloc( retBuffer, *l + 1 );

    if ( !retBuffer )
    {
        genericsExit( -1, "Out of memory" EOL );
    }

    retBuffer[*l] = '\0';

    return retBuffer;
}

#else

static bool _shellQuote( const char *in, char *out, size_t outLen )

/* Wrap in single quotes so the shell takes the path literally. Returns false if it doesn't fit. */

{
    size_t o = 0;

    if ( outLen < 3 )
    {
        return false;
    }

    out[o++] = '\'';

    for ( ; *in; in++ )
    {
        /* Worst case is four characters for this one, plus the closing quote and terminator */
        if ( o + 6 > outLen )
        {
            return false;
        }

        if ( *in == '\'' )
        {
            /* A single quote cannot appear inside single quotes, so close, escape it, and reopen */
            out[o++] = '\'';
            out[o++] = '\\';
            out[o++] = '\'';
            out[o++] = '\'';
        }
        else
        {
            out[o++] = *in;
        }
    }

    out[o++] = '\'';
    out[o] = 0;
    return true;
}

// ====================================================================================================

char *readsourcefile( char *path, size_t *l )

/* Return either a malloced buffer containing the source file, or NULL if the file isn't available */

{
    FILE *fd = NULL;
    static bool prettyPrinterTested = false;
    char commandLine[MAX_LINE_LEN];
    char quotedPath[MAX_LINE_LEN];
    bool isProcess = true;
    int cmdLen;

    char *retBuffer = ( char * )malloc( BLOCKSIZE );
    size_t insize = 0;

    if ( !retBuffer )
    {
        genericsExit( -1, "Out of memory" EOL );
    }

    /* The path goes through the shell, so it has to be quoted. If it won't fit, read the file directly. */
    if ( ( !prettyPrinterTested ) && ( _shellQuote( path, quotedPath, sizeof( quotedPath ) ) ) )
    {
        /* Try and grab the file via a prettyprinter. If that doesn't work, grab it via cat */
        if ( getenv( "ORB_PRETTYPRINTER" ) )
        {
            /* We have an environment variable containing the prettyprinter...lets use that */
            cmdLen = snprintf( commandLine, sizeof( commandLine ), "%s %s", getenv( "ORB_PRETTYPRINTER" ), quotedPath );
        }
        else
        {
            /* No environment variable, use the default */
            cmdLen = snprintf( commandLine, sizeof( commandLine ), "source-highlight -f esc -o STDOUT -i %s 2>/dev/null", quotedPath );
        }

        /* A truncated command would be run against the wrong file, so don't run it at all */
        if ( ( cmdLen > 0 ) && ( cmdLen < ( int )sizeof( commandLine ) ) )
        {
            fd = popen( commandLine, "r" );
        }

        /* Perform a single read...this will lead to a zero length read if the command wasn't valid */
        if ( fd )
        {
            insize = fread( retBuffer, 1, BLOCKSIZE, fd );
        }
    }

    if ( !insize )
    {
        if ( fd )
        {
            pclose( fd );
        }

        isProcess = false;

        if ( ( fd = fopen( path, "r" ) ) )
        {
            insize = fread( retBuffer, 1, BLOCKSIZE, fd );
        }

        /* Only give up on the prettyprinter if it produced nothing for a file that does have content. */
        /* A missing or empty file says nothing about whether the prettyprinter works.                 */
        if ( insize )
        {
            prettyPrinterTested = true;
        }
    }

    /* Record what we managed to read, by whichever mechanism */
    *l = insize;

    /* There may be more file to read...if so, then let's do it */
    while ( insize == BLOCKSIZE )
    {
        /* Make another block available */
        retBuffer = ( char * )realloc( retBuffer, *l + BLOCKSIZE );

        if ( !retBuffer )
        {
            genericsExit( -1, "Out of memory" EOL );
        }

        insize = fread( &retBuffer[*l], 1, BLOCKSIZE, fd );
        *l += insize;
    }

    /* Make sure we terminate with a 0 .. there will always be space for this, because the loop above */
    /* only finishes on a short read, which leaves at least one byte of the last block unused.        */
    retBuffer[( *l )++] = 0;

    /* Close the process or file, depending on what it was that actually got opened */
    if ( fd )
    {
        isProcess ? pclose( fd ) : fclose( fd );
    }

    /* Resize the memory to what was actually read in */
    if ( *l )
    {
        retBuffer = ( char * )realloc( retBuffer, *l );

        if ( !retBuffer )
        {
            genericsExit( -1, "Out of memory" EOL );
        }
    }
    else
    {
        free( retBuffer );
        retBuffer = NULL;
    }

    return retBuffer;
}

#endif

// ====================================================================================================
