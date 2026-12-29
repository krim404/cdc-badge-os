#include <unity.h>

#include "plugin_manager/PluginActionQueue.h"

using cdc::plugin_manager::PluginAction;
using cdc::plugin_manager::PluginActionQueue;

namespace {

constexpr uint32_t KEY    = 1;
constexpr uint32_t SELECT = 2;

PluginAction button(uint32_t code)
{
    PluginAction a{code, 0, 0};
    a.button = true;
    return a;
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_actions_keep_order_and_none_is_lost_up_to_the_capacity()
{
    PluginActionQueue q;
    for (uint32_t i = 0; i < PluginActionQueue::kCapacity; ++i) TEST_ASSERT_TRUE(q.push({KEY, 0, i}));
    TEST_ASSERT_FALSE(q.push({KEY, 0, 99}));
    const auto batch = q.take();
    TEST_ASSERT_TRUE(q.empty());
    TEST_ASSERT_EQUAL(PluginActionQueue::kCapacity, batch.count);
    for (uint32_t i = 0; i < batch.count; ++i) TEST_ASSERT_EQUAL(i, batch.items[i].data);
}

void test_single_action_does_not_repeat()
{
    PluginActionQueue q;
    TEST_ASSERT_TRUE(q.push({KEY, 0, '8'}));
    TEST_ASSERT_TRUE(q.push(button('8')));
    const auto batch = q.take();
    TEST_ASSERT_FALSE(batch.repeats(0));
    TEST_ASSERT_FALSE(batch.repeats(1));
    TEST_ASSERT_FALSE(batch.repeats(2));
}

void test_run_of_keys_repeats_across_buttons_until_its_last_key()
{
    PluginActionQueue q;
    TEST_ASSERT_TRUE(q.push({KEY, 0, '8'}));
    TEST_ASSERT_TRUE(q.push(button('8')));
    TEST_ASSERT_TRUE(q.push({KEY, 0, '8'}));
    TEST_ASSERT_TRUE(q.push({KEY, 0, '2'}));
    TEST_ASSERT_TRUE(q.push({SELECT, 0, 0}));
    TEST_ASSERT_TRUE(q.push({KEY, 0, '8'}));
    const auto batch = q.take();
    const bool want[] = {true, false, true, false, false, false};
    for (size_t i = 0; i < batch.count; ++i) TEST_ASSERT_EQUAL(want[i], batch.repeats(i));
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_actions_keep_order_and_none_is_lost_up_to_the_capacity);
    RUN_TEST(test_single_action_does_not_repeat);
    RUN_TEST(test_run_of_keys_repeats_across_buttons_until_its_last_key);
    return UNITY_END();
}
