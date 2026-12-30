/* Loader test image: C++ names, and a function that two files both have a private one of */
#include "shapes.h"

static int helper( int v )
{
    return sink( v + 1 );
}

namespace geometry
{

int Shape::area( int scale ) const
{
    return sink( _sides * scale );
}

int Shape::sides( void ) const
{
    return _sides;
}

int measure( int a )
{
    return sink( a );
}

int measure( int a, int b )
{
    return larger( sink( a ), sink( b ) );
}

int measure( const Shape &s )
{
    return s.perimeter( 2 ) + s.area( 3 );
}
}

int first( int v )
{
    return helper( v ) + geometry::larger( 1L, ( long )v );
}
