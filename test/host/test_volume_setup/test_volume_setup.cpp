/**
 * \file
 * \brief Host tests of the one-time setup of the file volume (plugin_manager
 *        VolumeSetup): which volume counts as set up, and the order of erase,
 *        format and mark with a power cut or an error at every step.
 */

#include <unity.h>

#include "../../../components/plugin_manager/include/plugin_manager/VolumeSetup.h"

using namespace cdc::plugin_manager;

namespace {

constexpr uint32_t kOffset = 0x9F0000;
constexpr uint32_t kSize = 0x600000;

struct PowerCut {};

/// Flash and NVS that survive a power cut; the cut comes before step cutAt.
struct Badge : VolumeOps {
    enum class Flash { Blank, OldData, OwnFiles, Damaged } flash = Flash::OldData;
    uint32_t offset = kOffset;
    uint32_t size = kSize;
    bool marked = false;
    uint64_t mark = 0;
    MarkRead readError = MarkRead::Found;
    bool failErase = false;
    bool failStore = false;
    bool mounted = false;
    int erases = 0;
    int step = 0;
    int cutAt = -1;

    void tick()
    {
        if (step++ == cutAt) throw PowerCut{};
    }
    bool isSetUp() override
    {
        const MarkRead read = readError == MarkRead::Unreadable ? readError : marked ? MarkRead::Found : MarkRead::Absent;
        return volumeIsSetUp(offset, size, read, mark);
    }
    bool isBlank() override { return flash == Flash::Blank; }
    bool erase() override
    {
        tick();
        ++erases;
        if (failErase) return false;
        flash = Flash::Damaged;  // partly erased
        tick();
        flash = Flash::Blank;
        return true;
    }
    bool mount() override
    {
        tick();
        if (flash == Flash::Blank) {
            flash = Flash::Damaged;  // partly formatted
            tick();
            flash = Flash::OwnFiles;
        }
        mounted = flash == Flash::OwnFiles;
        return mounted;
    }
    void unmount() override { mounted = false; }
    bool storeMark() override
    {
        tick();
        if (failStore) return false;
        marked = true;
        mark = volumeMark(offset, size);
        return true;
    }
    OpenResult boot(int cut = -1)
    {
        mounted = false;
        step = 0;
        cutAt = cut;
        return openVolume(*this);
    }
};

}  // namespace

void setUp(void) {}
void tearDown(void) {}

static void test_volume_at_a_new_place_is_erased_once(void)
{
    Badge badge;
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Emptied);
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Mounted);
    TEST_ASSERT_EQUAL_INT(1, badge.erases);
}

static void test_mark_of_another_place_does_not_count(void)
{
    Badge badge;
    badge.marked = true;
    badge.mark = volumeMark(0x770000, kSize);
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Emptied);
    badge.size = 0x500000;
    TEST_ASSERT_FALSE(badge.isSetUp());
}

static void test_blank_flash_is_formatted_without_notice(void)
{
    Badge badge;
    badge.flash = Badge::Flash::Blank;
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Mounted);
    TEST_ASSERT_TRUE(badge.marked);
    TEST_ASSERT_EQUAL_INT(0, badge.erases);
}

static void test_old_partition_table_stays_untouched(void)
{
    Badge badge;
    badge.offset = UNMARKED_VOLUME_OFFSET;
    badge.size = UNMARKED_VOLUME_SIZE;
    badge.flash = Badge::Flash::OwnFiles;
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Mounted);
    badge.flash = Badge::Flash::Damaged;
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, badge.erases);
    TEST_ASSERT_FALSE(badge.marked);
}

static void test_failed_mount_of_a_known_volume_erases_nothing(void)
{
    Badge badge;
    (void)badge.boot();
    badge.flash = Badge::Flash::Damaged;
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Failed);
    TEST_ASSERT_EQUAL_INT(1, badge.erases);
}

static void test_unreadable_mark_erases_nothing(void)
{
    Badge badge;
    badge.readError = MarkRead::Unreadable;
    TEST_ASSERT_TRUE(badge.boot() == OpenResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, badge.erases);
}

static void test_errors_leave_the_volume_unused(void)
{
    Badge erase;
    erase.failErase = true;
    TEST_ASSERT_TRUE(erase.boot() == OpenResult::Failed);
    TEST_ASSERT_FALSE(erase.marked);

    Badge store;
    store.failStore = true;
    TEST_ASSERT_TRUE(store.boot() == OpenResult::Failed);
    TEST_ASSERT_FALSE(store.mounted);
}

static void test_power_cut_at_every_step_ends_in_a_usable_volume(void)
{
    int cuts = 0;
    for (int cut = 0;; ++cut) {
        Badge badge;
        try {
            (void)badge.boot(cut);
            break;
        } catch (const PowerCut&) {
            ++cuts;
        }
        TEST_ASSERT_FALSE(badge.marked);
        TEST_ASSERT_TRUE(badge.boot() != OpenResult::Failed);
        TEST_ASSERT_TRUE(badge.flash == Badge::Flash::OwnFiles && badge.marked);
        TEST_ASSERT_TRUE(badge.boot() == OpenResult::Mounted);
    }
    TEST_ASSERT_EQUAL_INT(5, cuts);
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_volume_at_a_new_place_is_erased_once);
    RUN_TEST(test_mark_of_another_place_does_not_count);
    RUN_TEST(test_blank_flash_is_formatted_without_notice);
    RUN_TEST(test_old_partition_table_stays_untouched);
    RUN_TEST(test_failed_mount_of_a_known_volume_erases_nothing);
    RUN_TEST(test_unreadable_mark_erases_nothing);
    RUN_TEST(test_errors_leave_the_volume_unused);
    RUN_TEST(test_power_cut_at_every_step_ends_in_a_usable_volume);
    return UNITY_END();
}
