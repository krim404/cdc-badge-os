/**
 * \file
 * \brief Host test for the user id derived from the OpenPGP cardholder name
 *        (DO 5B), used for keys generated through the card interface.
 */

#include "../../../components/mod_gpg/src/openpgp/cardholder.cpp"

#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

static void check(const char* name, const char* expected) {
    char out[64];
    const size_t n = cardholder_name_to_uid(name, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING(expected, out);
    TEST_ASSERT_EQUAL(strlen(expected), n);
}

static void test_surname_given_names(void) {
    check("Doe<<John", "John Doe");
    check("Mustermann<<Erika<Maria", "Erika Maria Mustermann");
    check("van<der<Berg<<Anna", "Anna van der Berg");
}

static void test_without_separator(void) {
    check("Alice", "Alice");
    check("Alice Example", "Alice Example");
}

static void test_empty_parts_and_spaces(void) {
    check("", "");
    check("<<", "");
    check("Doe<<", "Doe");
    check("<<John", "John");
    check("  Doe<<<John<<", "John Doe");
}

static void test_does_not_fit(void) {
    char out[5];
    TEST_ASSERT_EQUAL(0, cardholder_name_to_uid("Doe<<John", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("", out);
    TEST_ASSERT_EQUAL(0, cardholder_name_to_uid(nullptr, out, sizeof(out)));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_surname_given_names);
    RUN_TEST(test_without_separator);
    RUN_TEST(test_empty_parts_and_spaces);
    RUN_TEST(test_does_not_fit);
    return UNITY_END();
}
