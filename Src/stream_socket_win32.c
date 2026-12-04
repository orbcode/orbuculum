#include <winsock2.h>

#include "stream_win32.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>

#include "generics.h"


struct Win32SocketStream
{
    struct Win32Stream base;
};

#define SELF( stream ) ( ( struct Win32SocketStream* )( stream ) )

// https://stackoverflow.com/a/14388707/995351
#define SO_REUSEPORT SO_REUSEADDR

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Private routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================


// ====================================================================================================
static enum TransmitResult _win32SocketStreamTransmit( struct Stream *stream, const void *buffer, size_t bufferSize,
        struct timeval *timeout, size_t *transmitSize )

{
    SOCKET s = ( SOCKET )( intptr_t )SELF( stream )->base.source;
    const char *p = buffer;
    ULONGLONG deadline = 0;

    if ( timeout )
    {
        deadline = GetTickCount64() + ( ULONGLONG )timeout->tv_sec * 1000 + timeout->tv_usec / 1000;
    }

    *transmitSize = 0;

    while ( *transmitSize < bufferSize )
    {
        fd_set writeFd;
        FD_ZERO( &writeFd );
        FD_SET( s, &writeFd );

        struct timeval tv;
        struct timeval *tvp = NULL;

        if ( timeout )
        {
            ULONGLONG now = GetTickCount64();
            ULONGLONG left = ( now < deadline ) ? deadline - now : 0;
            tv.tv_sec = ( long )( left / 1000 );
            tv.tv_usec = ( long )( ( left % 1000 ) * 1000 );
            tvp = &tv;
        }

        int r = select( 0, NULL, &writeFd, NULL, tvp );

        if ( r == SOCKET_ERROR )
        {
            return TRANSMIT_RESULT_ERROR;
        }

        if ( r == 0 )
        {
            return TRANSMIT_RESULT_TIMEOUT;
        }

        size_t remaining = bufferSize - *transmitSize;
        int result = send( s, p + *transmitSize, ( int )( remaining > INT_MAX ? INT_MAX : remaining ), 0 );

        if ( result == SOCKET_ERROR )
        {
            if ( WSAGetLastError() == WSAEWOULDBLOCK )
            {
                /* Buffer filled up since select(): wait for space again */
                continue;
            }

            return TRANSMIT_RESULT_ERROR;
        }

        *transmitSize += result;
    }

    return TRANSMIT_RESULT_OK;
}

// ====================================================================================================
static void _win32SocketStreamClose( struct Stream *stream )
{
    struct Win32SocketStream *self = SELF( stream );

    closesocket( ( intptr_t )self->base.source );
    self->base.source = INVALID_HANDLE_VALUE;

    streamWin32Close( &self->base );
}

// ====================================================================================================
static HANDLE _win32SocketStreamCreate( const char *server, int port )
{
    WSADATA wsaData;
    WSAStartup( MAKEWORD( 2, 2 ), &wsaData );

    int sockfd = socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );

    int flag = 1;
    setsockopt( sockfd, SOL_SOCKET, SO_REUSEPORT, ( const void * )&flag, sizeof( flag ) );

    if ( sockfd < 0 )
    {
        genericsReport( V_ERROR, "Error creating socket" EOL );
        return INVALID_HANDLE_VALUE;
    }

    struct hostent *serverEnt = gethostbyname( server );

    if ( !serverEnt )
    {
        close( sockfd );
        genericsReport( V_ERROR, "Cannot find host" EOL );
        return INVALID_HANDLE_VALUE;
    }

    struct sockaddr_in serv_addr;

    /* Now open the network connection */
    memset( &serv_addr, 0, sizeof( serv_addr ) );

    serv_addr.sin_family = AF_INET;

    memcpy( &serv_addr.sin_addr.s_addr, serverEnt->h_addr, serverEnt->h_length );

    serv_addr.sin_port = htons( port );

    if ( connect( sockfd, ( struct sockaddr * ) &serv_addr, sizeof( serv_addr ) ) < 0 )
    {
        close( sockfd );
        return INVALID_HANDLE_VALUE;
    }

    /* Non-blocking, so a send() to a peer that has stopped reading can't block past its
     * timeout. Receive uses overlapped ReadFile, which non-blocking mode doesn't affect. */
    u_long nonBlocking = 1;
    ioctlsocket( sockfd, FIONBIO, &nonBlocking );

    return ( HANDLE )( intptr_t )sockfd;
}

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Publicly available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================

// ====================================================================================================
struct Stream *streamCreateSocket( const char *server, int port )
{
    struct Win32SocketStream *stream = SELF( calloc( 1, sizeof( struct Win32SocketStream ) ) );

    if ( stream == NULL )
    {
        return NULL;
    }

    if ( !streamWin32Initialize( ( struct Win32Stream * )stream,  _win32SocketStreamCreate( server, port ) ) )
    {
        free( stream );
        return NULL;
    }

    stream->base.base.send = _win32SocketStreamTransmit;
    stream->base.base.close = _win32SocketStreamClose;

    return &stream->base.base;
}
// ====================================================================================================
