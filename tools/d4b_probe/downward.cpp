#include <core/base/vector3.h>
#include <core/geom/deviation.h>
int main()
{
    AutoRemesher::Vector3 v(1.0, 2.0, 3.0);
    return v.x() > 0.0 ? 0 : 1;
}
