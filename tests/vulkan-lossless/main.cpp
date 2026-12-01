#include <QCoreApplication>

#include "test_vulkan_lossless.h"

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    return runVulkanLosslessTests(argc, argv);
}
