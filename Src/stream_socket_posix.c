#include <errno.h>
#include "stream.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <errno.h>
#include <time.h>
#include <stdint.h>

#include "generics.h"

/* How long to wait for a connection before declaring failure */
#define CONNECT_WAIT_TIME_MS (2000)

/* Don't let a send to a closed peer raise SIGPIPE and kill the process. Linux has a
 * per-call flag; macOS/BSD use the SO_NOSIGPIPE socket option set at creation instead. */
#ifdef MSG_NOSIGNAL
    #define NOSIGNAL_FLAG MSG_NOSIGNAL
#else
    #define NOSIGNAL_FLAG 0
#endif

/* The socket is blocking, and a blocking send() waits until the whole buffer is queued,
 * which would bypass the timeout. MSG_DONTWAIT makes each call take only what fits, and
 * the loop goes back to select() for the rest. */
#define SEND_FLAGS ( MSG_DONTWAIT | NOSIGNAL_FLAG )

struct PosixSocketStream
{
    struct Stream base;
    int socket;
};

#define SELF(stream) ((struct PosixSocketStream*)(stream))

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Private routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
static enum ReceiveResult _posixSocketStreamReceive( struct Stream *stream, void *buffer, size_t bufferSize,
        struct timeval *timeout, size_t *receivedSize )
{
    struct PosixSocketStream *self = SELF( stream );

    *receivedSize = 0;

    fd_set readFd;
    FD_ZERO( &readFd );
    FD_SET( self->socket, &readFd );

    int r = select( self->socket + 1, &readFd, NULL, NULL, timeout );

    if ( r < 0 )
    {
        /* A signal arriving (the terminal being resized, for one) is not the connection failing */
        return ( errno == EINTR ) ? RECEIVE_RESULT_TIMEOUT : RECEIVE_RESULT_ERROR;
    }

    if ( r == 0 )
    {
        *receivedSize = 0;
        return RECEIVE_RESULT_TIMEOUT;
    }

    ssize_t result = recv( self->socket, buffer, bufferSize, 0 );

    if ( ( result < 0 ) && ( errno == EINTR ) )
    {
        return RECEIVE_RESULT_TIMEOUT;
    }

    if ( result <= 0 )
    {
        // report connection broken as error
        return RECEIVE_RESULT_ERROR;
    }

    *receivedSize = result;
    return RECEIVE_RESULT_OK;
}

// ====================================================================================================
static uint64_t _nowMs( void )
{
    struct timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return ( uint64_t )ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ====================================================================================================
static enum TransmitResult _posixSocketStreamTransmit( struct Stream *stream, const void *buffer, size_t bufferSize,
        struct timeval *timeout, size_t *transmitSize )
{
    struct PosixSocketStream *self = SELF( stream );
    const char *p = buffer;
    uint64_t deadline = 0;

    /* The timeout covers the whole call, not each select() */
    if ( timeout )
    {
        deadline = _nowMs() + ( uint64_t )timeout->tv_sec * 1000 + timeout->tv_usec / 1000;
    }

    *transmitSize = 0;

    while ( *transmitSize < bufferSize )
    {
        fd_set writeFd;
        FD_ZERO( &writeFd );
        FD_SET( self->socket, &writeFd );

        struct timeval tv;
        struct timeval *tvp = NULL;

        if ( timeout )
        {
            uint64_t now = _nowMs();
            uint64_t left = ( now < deadline ) ? deadline - now : 0;
            tv.tv_sec = left / 1000;
            tv.tv_usec = ( left % 1000 ) * 1000;
            tvp = &tv;
        }

        int r = select( self->socket + 1, NULL, &writeFd, NULL, tvp );

        if ( r < 0 )
        {
            if ( errno == EINTR )
            {
                /* A signal arriving is not the time running out; go around again with what is left of it */
                continue;
            }

            return TRANSMIT_RESULT_ERROR;
        }

        if ( r == 0 )
        {
            return TRANSMIT_RESULT_TIMEOUT;
        }

        ssize_t result = send( self->socket, p + *transmitSize, bufferSize - *transmitSize, SEND_FLAGS );

        if ( result < 0 )
        {
            if ( errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR )
            {
                /* Buffer filled up since select(), or a signal arrived before anything went: wait for space again */
                continue;
            }

            // report connection broken as error
            return TRANSMIT_RESULT_ERROR;
        }

        *transmitSize += result;
    }

    return TRANSMIT_RESULT_OK;
}

// ====================================================================================================
static void _posixSocketStreamClose( struct Stream *stream )
{
    struct PosixSocketStream *self = SELF( stream );
    close( self->socket );
}

// ====================================================================================================
static int _posixSocketStreamCreate( const char *server, int port )
{
    int sockfd = socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );
    int flag = 1;
    struct sockaddr_in serv_addr;
    struct hostent *serverEnt = gethostbyname( server );

    if ( !serverEnt )
    {
        close( sockfd );
        genericsReport( V_ERROR, "Cannot find host" EOL );
        return -1;
    }

    setsockopt( sockfd, SOL_SOCKET, SO_REUSEPORT, ( const void * )&flag, sizeof( flag ) );
#ifdef SO_NOSIGPIPE
    setsockopt( sockfd, SOL_SOCKET, SO_NOSIGPIPE, ( const void * )&flag, sizeof( flag ) );
#endif

    if ( sockfd < 0 )
    {
        genericsReport( V_ERROR, "Error creating socket" EOL );
        return -1;
    }


    /* Now open the network connection */
    memset( &serv_addr, 0, sizeof( serv_addr ) );

    serv_addr.sin_family = AF_INET;

    memcpy( &serv_addr.sin_addr.s_addr, serverEnt->h_addr, serverEnt->h_length );

    serv_addr.sin_port = htons( port );

    /* Make sure we don't wait too long before failing the call */
    int sockfd_flags_before = fcntl( sockfd, F_GETFL, 0 );

    fcntl( sockfd, F_SETFL, sockfd_flags_before | O_NONBLOCK );

    connect( sockfd, ( struct sockaddr * )&serv_addr, sizeof( serv_addr ) );

    if ( ( errno != EWOULDBLOCK ) && ( errno != EINPROGRESS ) )
    {
        close( sockfd );
        return -1;
    }

    struct pollfd pfds[] = { { .fd = sockfd, .events = POLLOUT } };

    if ( 0 == poll( pfds, 1, CONNECT_WAIT_TIME_MS ) )
    {
        close( sockfd );
        return -1;
    }

    socklen_t error;
    socklen_t len  = sizeof( socklen_t );

    if ( 0 != getsockopt( sockfd, SOL_SOCKET, SO_ERROR, &error, &len ) )
    {
        flag = -1;
    }

    fcntl( sockfd, F_SETFL, sockfd_flags_before );

    /* If we got an error give up */
    if ( 0 != error )
    {
        close( sockfd );
        return -1;
    }

    return sockfd;
}

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Publicly available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================

// Malloc leak is deliberately ignored. That is the central purpose of this code!
#pragma GCC diagnostic push
#if !defined(__clang__)
    #pragma GCC diagnostic ignored "-Wanalyzer-malloc-leak"
#endif

struct Stream *streamCreateSocket( const char *server, int port )
{
    struct PosixSocketStream *stream = SELF( calloc( 1, sizeof( struct PosixSocketStream ) ) );

    if ( stream == NULL )
    {
        return NULL;
    }

    stream->base.receive = _posixSocketStreamReceive;
    stream->base.send = _posixSocketStreamTransmit;
    stream->base.close = _posixSocketStreamClose;
    stream->socket = _posixSocketStreamCreate( server, port );

    if ( stream->socket == -1 )
    {
        free( stream );
        return NULL;
    }

    return &stream->base;
}
#pragma GCC diagnostic pop
// ====================================================================================================
