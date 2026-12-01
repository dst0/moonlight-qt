#include <QCoreApplication>

#include "test_d3d11_lossless.h"

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    return runD3d11LosslessTests(argc, argv);
}
