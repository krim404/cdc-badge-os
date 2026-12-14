/**
 * \file
 * \brief Host unit test for the vfat volume ownership between the badge's FAT
 *        driver and a USB host over mass storage.
 *
 * Direct unit test of the real header-only VolumeOwnership. Covers the one
 * owner rule, the stale badge view after a host session, and a reader thread
 * that races host release, badge re-initialisation and remounts (run it under
 * ThreadSanitizer as well).
 */

#include "../../../components/plugin_manager/include/plugin_manager/VolumeOwnership.h"

#include <atomic>
#include <cstdint>
#include <thread>
#include <unity.h>

using cdc::plugin_manager::VolumeOwnership;

void setUp(void) {}
void tearDown(void) {}

static bool ok() { return true; }

static void test_badge_owns_a_fresh_volume(void) {
    VolumeOwnership owner;
    TEST_ASSERT_FALSE(owner.hostActive());
    TEST_ASSERT_FALSE(owner.badgeStale());
    TEST_ASSERT_TRUE(owner.badgeAccess(ok));
    TEST_ASSERT_FALSE(owner.hostAccess(ok));
}

static void test_host_session_excludes_the_badge(void) {
    VolumeOwnership owner;
    TEST_ASSERT_TRUE(owner.hostTake());
    TEST_ASSERT_FALSE(owner.hostTake());
    TEST_ASSERT_TRUE(owner.hostActive());
    TEST_ASSERT_TRUE(owner.hostAccess(ok));
    TEST_ASSERT_TRUE(owner.badgeStale());
    TEST_ASSERT_FALSE(owner.badgeAccess(ok));
    TEST_ASSERT_FALSE(owner.badgeInit());
    TEST_ASSERT_FALSE(owner.badgeAccess(ok));
}

static void test_badge_view_stays_stale_until_reinit(void) {
    VolumeOwnership owner;
    owner.hostTake();
    TEST_ASSERT_TRUE(owner.hostRelease());
    TEST_ASSERT_FALSE(owner.hostRelease());
    TEST_ASSERT_FALSE(owner.hostAccess(ok));
    TEST_ASSERT_TRUE(owner.badgeStale());
    TEST_ASSERT_FALSE(owner.badgeAccess(ok));
    TEST_ASSERT_TRUE(owner.badgeInit());
    TEST_ASSERT_FALSE(owner.badgeStale());
    TEST_ASSERT_TRUE(owner.badgeAccess(ok));
}

static void test_failed_access_reports_failure(void) {
    VolumeOwnership owner;
    TEST_ASSERT_FALSE(owner.badgeAccess([] { return false; }));
    owner.hostTake();
    TEST_ASSERT_FALSE(owner.hostAccess([] { return false; }));
}

/** \brief Model state shared by the racing threads. */
struct Race {
    VolumeOwnership owner;
    bool mounted = true;           // changed only inside owner.exclusive()
    int inside = 0;                // accesses in flight, guarded by the owner
    uint32_t hostWrites = 0;       // guarded by the owner
    uint32_t badgeView = 0;        // host write count the badge view was read at
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> violations{0};
    std::atomic<uint32_t> hostAccesses{0};
    std::atomic<uint32_t> badgeReads{0};
};

static constexpr int kRounds = 20000;

static void test_reader_thread_races_release_and_remount(void) {
    Race r;

    std::thread host([&r] {
        while (!r.stop) {
            r.owner.hostTake();
            const bool wrote = r.owner.hostAccess([&r] {
                if (!r.mounted) return false;
                if (++r.inside != 1) r.violations++;
                ++r.hostWrites;
                --r.inside;
                return true;
            });
            if (wrote) r.hostAccesses++;
        }
    });

    std::thread badge([&r] {
        while (!r.stop) {
            if (r.owner.badgeStale()) {
                if (!r.owner.badgeInit()) continue;
                r.owner.badgeAccess([&r] {
                    r.badgeView = r.hostWrites;
                    return true;
                });
            }
            const bool read = r.owner.badgeAccess([&r] {
                if (!r.mounted) return false;
                if (++r.inside != 1) r.violations++;
                if (r.owner.hostActive() || r.badgeView != r.hostWrites) r.violations++;
                --r.inside;
                return true;
            });
            if (read) r.badgeReads++;
        }
    });

    for (int i = 0; i < kRounds; ++i) {
        r.owner.hostRelease();
        if (i % 8 == 0) {
            r.owner.exclusive([&r] { return r.mounted = !r.mounted; });
        }
        std::this_thread::yield();
    }
    r.stop = true;
    host.join();
    badge.join();

    TEST_ASSERT_EQUAL_UINT32(0, r.violations.load());
    TEST_ASSERT_TRUE(r.hostAccesses.load() > 0);
    TEST_ASSERT_TRUE(r.badgeReads.load() > 0);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_badge_owns_a_fresh_volume);
    RUN_TEST(test_host_session_excludes_the_badge);
    RUN_TEST(test_badge_view_stays_stale_until_reinit);
    RUN_TEST(test_failed_access_reports_failure);
    RUN_TEST(test_reader_thread_races_release_and_remount);
    return UNITY_END();
}
