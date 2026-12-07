#include "database/database.h"
#include "database/hash_store.h"

#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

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

TEST(DatabaseTest, SetsAndReplacesExpiration) {
    using namespace std::chrono_literals;
    miniredis::database::Database database;

    ASSERT_TRUE(database.Set("key", "first", 500ms));
    EXPECT_GT(database.TtlMilliseconds("key"), 0);
    database.Set("key", "persistent");
    EXPECT_EQ(database.TtlMilliseconds("key"), -1);
    EXPECT_EQ(database.Get("key"), std::optional<std::string>{"persistent"});

    ASSERT_TRUE(database.Set("key", "second", 500ms));
    EXPECT_EQ(database.Get("key"), std::optional<std::string>{"second"});
    EXPECT_TRUE(database.Expire("key", 1000ms).value());
    EXPECT_GT(database.TtlMilliseconds("key"), 0);
}

TEST(DatabaseTest, ReportsExpirationAndPersistenceSemantics) {
    using namespace std::chrono_literals;
    miniredis::database::Database database;
    database.Set("persistent", "value");

    EXPECT_EQ(database.TtlSeconds("persistent"), -1);
    EXPECT_EQ(database.TtlMilliseconds("missing"), -2);
    EXPECT_FALSE(database.Expire("missing", 1s).value());
    EXPECT_FALSE(database.Persist("persistent"));

    ASSERT_TRUE(database.Expire("persistent", 1s).value());
    EXPECT_TRUE(database.Persist("persistent"));
    EXPECT_EQ(database.TtlMilliseconds("persistent"), -1);
    EXPECT_FALSE(database.Persist("persistent"));
}

TEST(DatabaseTest, ExpirationDeletesKeyAndAllMetadataLazily) {
    using namespace std::chrono_literals;
    miniredis::database::Database database(5ms);
    ASSERT_TRUE(database.Set("temporary", "value", 25ms));
    std::this_thread::sleep_for(40ms);

    EXPECT_FALSE(database.Get("temporary").has_value());
    EXPECT_FALSE(database.Exists("temporary"));
    EXPECT_EQ(database.TtlMilliseconds("temporary"), -2);
    EXPECT_EQ(database.Size(), 0);
}

TEST(DatabaseTest, ExpiresKeysIndependentlyAndCountsOnlyLiveKeys) {
    using namespace std::chrono_literals;
    miniredis::database::Database database(5ms);
    ASSERT_TRUE(database.Set("short", "1", 25ms));
    ASSERT_TRUE(database.Set("long", "2", 500ms));
    std::this_thread::sleep_for(60ms);

    EXPECT_FALSE(database.Exists("short"));
    EXPECT_TRUE(database.Exists("long"));
    EXPECT_EQ(database.Size(), 1);
}

TEST(DatabaseTest, ExpireWithNonpositiveDurationDeletesExistingKey) {
    using namespace std::chrono_literals;
    miniredis::database::Database database;
    database.Set("key", "value");

    EXPECT_TRUE(database.Expire("key", 0ms).value());
    EXPECT_FALSE(database.Exists("key"));
    EXPECT_FALSE(database.Expire("missing", 0ms).value());
}

TEST(DatabaseTest, DeleteRemovesValueAndExpirationMetadata) {
    using namespace std::chrono_literals;
    miniredis::database::Database database;
    ASSERT_TRUE(database.Set("key", "value", 1s));

    EXPECT_TRUE(database.Delete("key"));
    EXPECT_FALSE(database.Delete("key"));
    EXPECT_EQ(database.TtlMilliseconds("key"), -2);
}

TEST(DatabaseTest, BackgroundExpirationWorkerStopsCleanly) {
    using namespace std::chrono_literals;
    const auto start = std::chrono::steady_clock::now();
    {
        miniredis::database::Database database(5ms);
        ASSERT_TRUE(database.Set("temporary", "value", 20ms));
        std::this_thread::sleep_for(60ms);
        EXPECT_FALSE(database.Get("temporary").has_value());
    }
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
}

TEST(DatabaseTest, SerializesConcurrentOperationsWithExpirationCleanup) {
    using namespace std::chrono_literals;
    miniredis::database::Database database(1ms);
    std::thread writer([&database] {
        for (int index = 0; index < 250; ++index) {
            const std::string key = "key-" + std::to_string(index);
            static_cast<void>(
                database.Set(key, "value", std::chrono::milliseconds{5}));
            static_cast<void>(database.Expire(key, std::chrono::milliseconds{5}));
            static_cast<void>(database.Persist(key));
            static_cast<void>(database.Delete(key));
        }
    });
    std::thread reader([&database] {
        for (int index = 0; index < 250; ++index) {
            const std::string key = "key-" + std::to_string(index);
            static_cast<void>(database.Get(key));
            static_cast<void>(database.Exists(key));
            static_cast<void>(database.TtlMilliseconds(key));
            static_cast<void>(database.Size());
            if (index % 25 == 0) {
                database.Clear();
            }
        }
    });

    writer.join();
    reader.join();
    database.Clear();
    EXPECT_EQ(database.Size(), 0);
}

TEST(DatabaseTest, RejectsNonpositiveCleanupInterval) {
    EXPECT_THROW(miniredis::database::Database(std::chrono::milliseconds{0}),
                 std::invalid_argument);
}
