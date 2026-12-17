#include <QCoreApplication>

#include "test_d3d11_lossless.h"
#include "test_d3d11_ycocgr.h"

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    int failures = 0;
    failures += runD3d11LosslessTests(argc, argv) != 0;
    failures += runD3d11YCoCgRTests(argc, argv) != 0;
    return failures ? 1 : 0;
}
