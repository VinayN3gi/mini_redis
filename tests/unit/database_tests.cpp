#include "database/database.h"
#include "database/hash_store.h"

#include <gtest/gtest.h>

TEST(HashStoreTest, InsertsAndRetrievesValues) {
    miniredis::database::HashStore store;

    store.Set("name", "Vinay");

    EXPECT_EQ(store.Get("name"), std::optional<std::string>{"Vinay"});
}

TEST(HashStoreTest, OverwritesExistingValues) {
    miniredis::database::HashStore store;
    store.Set("name", "first");

    store.Set("name", "second");

    EXPECT_EQ(store.Get("name"), std::optional<std::string>{"second"});
    EXPECT_EQ(store.Size(), 1);
}

TEST(HashStoreTest, DeletesKeysAndReportsWhetherTheyExisted) {
    miniredis::database::HashStore store;
    store.Set("name", "Vinay");

    EXPECT_TRUE(store.Delete("name"));
    EXPECT_FALSE(store.Delete("name"));
    EXPECT_FALSE(store.Exists("name"));
}

TEST(HashStoreTest, ChecksExistenceAndSize) {
    miniredis::database::HashStore store;
    store.Set("first", "1");
    store.Set("second", "2");

    EXPECT_TRUE(store.Exists("first"));
    EXPECT_FALSE(store.Exists("missing"));
    EXPECT_EQ(store.Size(), 2);
}

TEST(HashStoreTest, ClearsAllKeys) {
    miniredis::database::HashStore store;
    store.Set("first", "1");
    store.Set("second", "2");

    store.Clear();

    EXPECT_EQ(store.Size(), 0);
    EXPECT_FALSE(store.Get("first").has_value());
}

TEST(DatabaseTest, ReturnsNoValueForMissingKey) {
    const miniredis::database::Database database;

    EXPECT_FALSE(database.Get("missing").has_value());
}
