// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// The compact property storage of objects (step 1.4p): order, attributes,
// accessors, churn, shared names, and the sizes it is there for

#include <gtest/gtest.h>
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/property_table.hpp"
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Zepra::Runtime;

namespace {

std::string keysOf(const PropertyTable& table) {
    std::string all;
    table.forEach([&](const PropertyTable::Slot& slot) { (all += slot.name()->text()) += ','; });
    return all;
}

constexpr uint8_t kAll = static_cast<uint8_t>(PropertyAttribute::Default);

} // namespace

// A third of what they were (336, 376, 408 and 688 bytes) at most
TEST(PropertyTable, CellsAreSmall) {
    EXPECT_LE(sizeof(Object), 96u);
    EXPECT_LE(sizeof(Array), 112u);   // (cells come in steps of 16 bytes)
    EXPECT_LE(sizeof(String), 136u);
    EXPECT_LE(sizeof(Function), 152u);
    EXPECT_EQ(sizeof(PropertyTable), sizeof(void*));
    EXPECT_EQ(sizeof(PropertyTable::Slot), 16u);
}

// Random adds, updates and removes against a plain model, small and large
TEST(PropertyTable, AgreesWithAModel) {
    for (int keys : {3, 8, 9, 40, 900}) {
        std::mt19937 random(static_cast<unsigned>(keys));
        PropertyTable table;
        std::map<std::string, double> model;
        std::vector<std::string> order;
        for (int step = 0; step < 20000; ++step) {
            const std::string key = "k" + std::to_string(random() % static_cast<unsigned>(keys));
            PropertyTable::Slot* slot = table.find(key);
            ASSERT_EQ(slot != nullptr, model.count(key) == 1) << key;
            if (slot) ASSERT_EQ(slot->value().toNumber(), model[key]);
            if (random() % 3 == 0) {
                if (!slot) continue;
                table.remove(*slot);
                model.erase(key);
                order.erase(std::find(order.begin(), order.end(), key));
            } else {
                if (slot) {
                    slot->setValue(Value::number(step));
                } else {
                    table.add(key, kAll, Value::number(step));
                    order.push_back(key);
                }
                model[key] = step;
            }
            ASSERT_EQ(table.size(), model.size());
        }
        std::string expected;
        for (const auto& key : order) (expected += key) += ',';
        EXPECT_EQ(keysOf(table), expected) << keys;
    }
}

TEST(PropertyTable, AccessorsAndAttributes) {
    Object object;
    PropertyDescriptor pair;
    pair.getter = Value::number(1);
    pair.setter = Value::number(2);
    pair.attributes = PropertyAttribute::Configurable;
    object.set("before", Value::number(0));
    ASSERT_TRUE(object.defineProperty("x", pair));

    Value value;
    const PropertyDescriptor* accessor = nullptr;
    ASSERT_TRUE(object.lookupProperty("x", value, accessor));
    ASSERT_NE(accessor, nullptr);
    for (int i = 0; i < 100; ++i) object.set("more" + std::to_string(i), Value::number(i));
    const PropertyDescriptor* again = nullptr;
    ASSERT_TRUE(object.lookupProperty("x", value, again));
    EXPECT_EQ(again, accessor) << "a descriptor stays where it is while the table grows";

    auto described = object.getOwnPropertyDescriptor("x");
    ASSERT_TRUE(described.has_value());
    EXPECT_EQ(described->getter.toNumber(), 1);
    EXPECT_EQ(described->attributes, PropertyAttribute::Configurable);

    PropertyDescriptor fixed;  // turned into a constant
    fixed.value = Value::number(5);
    fixed.attributes = PropertyAttribute::None;
    ASSERT_TRUE(object.defineProperty("x", fixed));
    EXPECT_FALSE(object.getOwnPropertyDescriptor("x")->isAccessorDescriptor());
    EXPECT_FALSE(object.set("x", Value::number(6)));
    EXPECT_FALSE(object.deleteProperty("x"));
    EXPECT_EQ(object.get("x").toNumber(), 5);
    EXPECT_EQ(object.getOwnPropertyNames()[1], "x") << "redefining keeps the place";
}

// Filled and emptied over and over, a table stays the size its contents need
TEST(PropertyTable, NamesAreSharedAndGoWithTheLastUser) {
    const size_t before = PropertyName::count();
    {
        std::vector<std::unique_ptr<PropertyTable>> tables;
        for (int i = 0; i < 100; ++i) {
            tables.push_back(std::make_unique<PropertyTable>());
            tables.back()->add("a name only this test uses", kAll, Value::number(i));
            tables.back()->add("another one", kAll, Value::number(i));
        }
        EXPECT_EQ(PropertyName::count(), before + 2);
    }
    EXPECT_EQ(PropertyName::count(), before);
    {
        PropertyTable queue;
        for (int i = 0; i < 100000; ++i) {
            queue.add("q" + std::to_string(i), kAll, Value::number(i));
            if (i >= 5) queue.remove(*queue.find("q" + std::to_string(i - 5)));
        }
        EXPECT_EQ(PropertyName::count(), before + 5);
        EXPECT_EQ(keysOf(queue), "q99995,q99996,q99997,q99998,q99999,");
    }
    EXPECT_EQ(PropertyName::count(), before);
}

// Page and worker threads make and drop the same names
TEST(PropertyTable, NamesFromManyThreads) {
    const size_t before = PropertyName::count();
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([] {
            for (int round = 0; round < 3000; ++round) {
                PropertyTable table;
                for (int i = 0; i < 12; ++i) table.add("shared" + std::to_string(i), kAll, Value::number(i));
                for (int i = 0; i < 12; ++i) ASSERT_NE(table.find("shared" + std::to_string(i)), nullptr);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(PropertyName::count(), before);
}
