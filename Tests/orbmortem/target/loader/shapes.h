/* Things with names that need demangling, for the loader tests. See Makefile. */
#ifndef SHAPES_H
#define SHAPES_H

extern "C" int sink( int v );

namespace geometry
{

class Shape
{
public:
    explicit Shape( int sides ) : _sides( sides ) {}
    int area( int scale ) const;
    int sides( void ) const;

    /* Written in the header, and so compiled into whatever uses it */
    int perimeter( int edge ) const
    {
        return sink( _sides * edge );
    }

private:
    int _sides;
};

template <typename T> T larger( T a, T b )
{
    return ( sink( 0 ), ( a > b ) ? a : b );
}

int measure( int a );
int measure( int a, int b );
int measure( const Shape &s );
}

extern "C" int first( int v );
extern "C" int second( int v );
#endif
