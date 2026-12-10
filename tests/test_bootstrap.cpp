#include <gtest/gtest.h>
#include <windows.h>

// Wave 0 工程底座冒烟用例：验证 RecorderCore 占位目标链接、平台宏锁定与基础 Windows API 可用性
TEST(Wave0BootstrapTest, PlatformMacroLockedToWin7Baseline) {
    EXPECT_EQ(_WIN32_WINNT, 0x0601);
    EXPECT_EQ(WINVER, 0x0601);
}

TEST(Wave0BootstrapTest, HighResolutionQpcAvailable) {
    LARGE_INTEGER freq{};
    LARGE_INTEGER counter{};
    ASSERT_NE(QueryPerformanceFrequency(&freq), FALSE);
    ASSERT_GT(freq.QuadPart, 0);
    ASSERT_NE(QueryPerformanceCounter(&counter), FALSE);
    EXPECT_GT(counter.QuadPart, 0);
}
