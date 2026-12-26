/*
 * Copyright 2018- The Pixie Authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <gmock/gmock.h>
#include <google/protobuf/text_format.h>
#include <google/protobuf/util/message_differencer.h>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <vector>

#include "src/common/testing/testing.h"
#include "src/table_store/schema/relation.h"
#include "src/table_store/schema/row_descriptor.h"
#include "src/table_store/table/table_store.h"

namespace px {
namespace table_store {

using table_store::Table;
using table_store::schema::RowDescriptor;
using types::ColumnWrapperRecordBatch;

class TableStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    rel1 = schema::Relation({types::DataType::BOOLEAN, types::DataType::FLOAT64},
                            {"table1col1", "table1col2"});
    rel2 =
        schema::Relation({types::DataType::INT64, types::DataType::FLOAT64, types::DataType::INT64},
                         {"table2col1", "table2col2", "table2col3"});
    table1 = Table::Create("test_table1", rel1);
    table2 = Table::Create("test_table2", rel2);
  }

  std::unique_ptr<ColumnWrapperRecordBatch> MakeRel1ColumnWrapperBatch() {
    std::vector<types::BoolValue> col1 = {true, true, false};
    std::vector<types::Float64Value> col2 = {1.1, 5.0, 2.9};
    auto wrapper_batch_1 = std::make_unique<types::ColumnWrapperRecordBatch>();
    auto col_wrapper_1 = std::make_shared<types::BoolValueColumnWrapper>(3);
    auto col_wrapper_2 = std::make_shared<types::Float64ValueColumnWrapper>(3);
    col_wrapper_1->Clear();
    col_wrapper_1->AppendFromVector(col1);
    col_wrapper_2->Clear();
    col_wrapper_2->AppendFromVector(col2);
    wrapper_batch_1->push_back(col_wrapper_1);
    wrapper_batch_1->push_back(col_wrapper_2);
    return wrapper_batch_1;
  }

  std::shared_ptr<Table> table1;
  std::shared_ptr<Table> table2;
  schema::Relation rel1;
  schema::Relation rel2;
};

TEST_F(TableStoreTest, basic) {
  auto table_store = TableStore();
  table_store.AddTable(table1, "a");
  table_store.AddTable(table2, "b");

  auto lookup = table_store.GetRelationMap();
  EXPECT_EQ(2, lookup->size());
  EXPECT_EQ(types::DataType::BOOLEAN, lookup->at("a").GetColumnType(0));
  EXPECT_EQ("table1col1", lookup->at("a").GetColumnName(0));
  EXPECT_EQ(types::DataType::FLOAT64, lookup->at("a").GetColumnType(1));
  EXPECT_EQ("table1col2", lookup->at("a").GetColumnName(1));
  EXPECT_EQ(types::DataType::INT64, lookup->at("b").GetColumnType(0));
  EXPECT_EQ("table2col1", lookup->at("b").GetColumnName(0));
  EXPECT_EQ(types::DataType::FLOAT64, lookup->at("b").GetColumnType(1));
  EXPECT_EQ("table2col2", lookup->at("b").GetColumnName(1));
  EXPECT_EQ(types::DataType::INT64, lookup->at("b").GetColumnType(2));
  EXPECT_EQ("table2col3", lookup->at("b").GetColumnName(2));
}

TEST_F(TableStoreTest, get_table_ids) {
  auto table_store = TableStore();
  table_store.AddTable(table1, "a", 1);
  table_store.AddTable(table2, "b", 20);

  EXPECT_THAT(table_store.GetTableIDs(), ::testing::UnorderedElementsAre(1, 20));
}

TEST_F(TableStoreTest, table_id_aliasing) {
  auto table_store = TableStore();

  const uint64_t kTableID = 1;
  const uint64_t kAliasID = 5;

  table_store.AddTable(table1, "a", kTableID);
  EXPECT_OK(table_store.AddTableAlias(kAliasID, "a"));

  Table* table;

  table = table_store.GetTable("a");
  EXPECT_EQ(table->GetTableStats().bytes, 0);
  EXPECT_EQ(table->GetTableStats().batches_added, 0);

  table = table_store.GetTable(kTableID);
  EXPECT_EQ(table->GetTableStats().bytes, 0);
  EXPECT_EQ(table->GetTableStats().batches_added, 0);

  table = table_store.GetTable(kAliasID);
  EXPECT_EQ(table->GetTableStats().bytes, 0);
  EXPECT_EQ(table->GetTableStats().batches_added, 0);

  EXPECT_OK(table_store.AppendData(kTableID, "", MakeRel1ColumnWrapperBatch()));

  table = table_store.GetTable("a");
  EXPECT_EQ(table->GetTableStats().bytes, 27);
  EXPECT_EQ(table->GetTableStats().batches_added, 1);

  table = table_store.GetTable(kTableID);
  EXPECT_EQ(table->GetTableStats().bytes, 27);
  EXPECT_EQ(table->GetTableStats().batches_added, 1);

  table = table_store.GetTable(kAliasID);
  EXPECT_EQ(table->GetTableStats().bytes, 27);
  EXPECT_EQ(table->GetTableStats().batches_added, 1);

  EXPECT_OK(table_store.AppendData(kAliasID, "", MakeRel1ColumnWrapperBatch()));

  table = table_store.GetTable("a");
  EXPECT_EQ(table->GetTableStats().bytes, 54);
  EXPECT_EQ(table->GetTableStats().batches_added, 2);

  table = table_store.GetTable(kTableID);
  EXPECT_EQ(table->GetTableStats().bytes, 54);
  EXPECT_EQ(table->GetTableStats().batches_added, 2);

  table = table_store.GetTable(kAliasID);
  EXPECT_EQ(table->GetTableStats().bytes, 54);
  EXPECT_EQ(table->GetTableStats().batches_added, 2);
}

using TableStoreDeathTest = TableStoreTest;
TEST_F(TableStoreDeathTest, rewrite_fails) {
  auto table_store = TableStore();
  table_store.AddTable(table1, "a");

  auto lookup = table_store.GetRelationMap();
  EXPECT_EQ(1, lookup->size());
  EXPECT_EQ(table1->GetRelation(), lookup->at("a"));
  EXPECT_FALSE(table2->GetRelation() == lookup->at("a"));

  EXPECT_DEBUG_DEATH(table_store.AddTable(table2, "a"), "name_to_relation_map_iter->second == .*");
}

const char* kTableStoreProto = R"proto(
relation_map {
  key: "a"
  value {
    columns {
      column_name: "table1col1"
      column_type: BOOLEAN
      column_semantic_type: ST_NONE
    }
    columns {
      column_name: "table1col2"
      column_type: FLOAT64
      column_semantic_type: ST_NONE
    }
  }
}
relation_map {
  key: "b"
  value {
    columns {
      column_name: "table1col1"
      column_type: BOOLEAN
      column_semantic_type: ST_NONE
    }
    columns {
      column_name: "table1col2"
      column_type: FLOAT64
      column_semantic_type: ST_NONE
    }
  }
}
)proto";
TEST_F(TableStoreTest, to_proto) {
  auto table_store = TableStore();
  table_store.AddTable(table1, "a");
  table_store.AddTable(table1, "b");
  schemapb::Schema actual_schema;
  schemapb::Schema expected_schema;
  EXPECT_OK(table_store.SchemaAsProto(&actual_schema));
  VLOG(2) << actual_schema.DebugString();

  ASSERT_TRUE(google::protobuf::TextFormat::MergeFromString(kTableStoreProto, &expected_schema));
  EXPECT_TRUE(google::protobuf::util::MessageDifferencer::Equals(actual_schema, expected_schema));
}

class TableStoreTabletsTest : public TableStoreTest {
 protected:
  void SetUp() override {
    TableStoreTest::SetUp();
    tablet1_1 = Table::Create("test_table1", rel1);
    tablet1_2 = Table::Create("test_table1", rel1);
    tablet2_1 = Table::Create("test_table2", rel2);
  }

  std::shared_ptr<Table> tablet1_1;
  std::shared_ptr<Table> tablet1_2;
  std::shared_ptr<Table> tablet2_1;
};

TEST_F(TableStoreTabletsTest, tablet_test) {
  auto table_store = TableStore();
  uint64_t table_id = 123;
  types::TabletID tablet1_id = "456";
  types::TabletID tablet2_id = "789";

  // Create the containing table and add the tablets to the table.
  table_store.AddTable(tablet1_1, "a", table_id, tablet1_id);
  table_store.AddTable(tablet1_2, "a", table_id, tablet2_id);

  Table* tablet1 = table_store.GetTable("a", tablet1_id);
  EXPECT_EQ(tablet1->GetTableStats().bytes, 0);
  EXPECT_EQ(tablet1->GetTableStats().batches_added, 0);

  Table* tablet2 = table_store.GetTable("a", tablet2_id);
  EXPECT_EQ(tablet2->GetTableStats().bytes, 0);
  EXPECT_EQ(tablet2->GetTableStats().batches_added, 0);
  EXPECT_NE(tablet1, tablet2);

  EXPECT_OK(table_store.AppendData(table_id, tablet1_id, MakeRel1ColumnWrapperBatch()));

  // Compare the properties of the tablets.

  // Tablet 1 should have new bytes and batches.
  EXPECT_EQ(tablet1->GetTableStats().bytes, 27);
  EXPECT_EQ(tablet1->GetTableStats().batches_added, 1);

  // Tablet 2 shouldn't change.
  EXPECT_EQ(tablet2->GetTableStats().bytes, 0);
  EXPECT_EQ(tablet2->GetTableStats().batches_added, 0);
}

// Test to make sure that appending data makes a tablet.
TEST_F(TableStoreTabletsTest, add_tablet_on_append_data) {
  auto table_store = TableStore();
  uint64_t table_id = 123;
  types::TabletID tablet1_id = "456";
  types::TabletID tablet2_id = "789";

  // Only add tablet 2.
  table_store.AddTable(tablet1_1, "a", table_id, tablet2_id);

  Table* tablet2 = table_store.GetTable("a", tablet2_id);
  EXPECT_EQ(tablet2->GetTableStats().bytes, 0);
  EXPECT_EQ(tablet2->GetTableStats().batches_added, 0);

  EXPECT_OK(table_store.AppendData(table_id, tablet1_id, MakeRel1ColumnWrapperBatch()));

  // Tablet 1 should have new bytes and batches.
  Table* tablet1 = table_store.GetTable("a", tablet1_id);
  EXPECT_EQ(tablet1->GetTableStats().bytes, 27);
  EXPECT_EQ(tablet1->GetTableStats().batches_added, 1);

  // Tablet 2 shouldn't change.
  EXPECT_EQ(tablet2->GetTableStats().bytes, 0);
  EXPECT_EQ(tablet2->GetTableStats().batches_added, 0);
}

using TableStoreTabletsDeathTest = TableStoreTabletsTest;
TEST_F(TableStoreTabletsDeathTest, tablet_test) {
  auto table_store = TableStore();
  uint64_t table_id = 123;
  types::TabletID tablet1_id = "456";
  types::TabletID tablet2_id = "789";
  types::TabletID tablet3_id = "654";

  table_store.AddTable(tablet1_1, "a", table_id, tablet1_id);
  table_store.AddTable(tablet1_2, "a", table_id, tablet2_id);
  EXPECT_DEBUG_DEATH(table_store.AddTable(tablet2_1, "a", table_id, tablet3_id), "");
}

TEST_F(TableStoreTest, ConcurrentAddTableAndAppendData) {
  TableStore table_store;
  table_store.AddTable(table1, "static_table", 1);
  EXPECT_TRUE(table_store.HasTable(1));
  EXPECT_FALSE(table_store.HasTable(24));

  std::thread writer([&]() {
    for (uint64_t id = 10; id < 60; ++id) {
      auto dyn_table = Table::Create(absl::StrCat("dyn_", id), rel1);
      table_store.AddTable(dyn_table, absl::StrCat("dyn_", id), id);
    }
  });

  std::thread appender([&]() {
    for (int iter = 0; iter < 100; ++iter) {
      EXPECT_OK(table_store.AppendData(1, "", MakeRel1ColumnWrapperBatch()));
      for (uint64_t id = 10; id < 60; ++id) {
        if (table_store.HasTable(id)) {
          EXPECT_OK(table_store.AppendData(id, "", MakeRel1ColumnWrapperBatch()));
        }
      }
      auto rel_map = table_store.GetRelationMap();
      EXPECT_GE(rel_map->size(), 1U);
    }
  });

  writer.join();
  appender.join();
  EXPECT_TRUE(table_store.HasTable(24));
}

TEST_F(TableStoreTest, AtomicTableSwapPreservesSharedSnapshot) {
  TableStore table_store;
  const uint64_t kTableID = 42;
  table_store.AddTable(table1, "snapshot_table", kTableID);
  EXPECT_OK(table_store.AppendData(kTableID, "", MakeRel1ColumnWrapperBatch()));

  auto pinned_old = table_store.GetTableShared("snapshot_table");
  ASSERT_NE(pinned_old, nullptr);
  EXPECT_EQ(pinned_old->GetTableStats().batches_added, 1);

  Table::Cursor old_cursor(pinned_old.get());
  EXPECT_FALSE(old_cursor.Done());

  // Replace the table atomically with a fresh empty snapshot.
  auto replacement = Table::Create("snapshot_table", rel1);
  table_store.AddTable(replacement, "snapshot_table", kTableID);

  auto current = table_store.GetTableShared("snapshot_table");
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current.get(), replacement.get());
  EXPECT_EQ(current->GetTableStats().batches_added, 0);

  // Concurrent reader holding pinned_old continues reading the previous snapshot safely.
  ASSERT_OK_AND_ASSIGN(auto batch, old_cursor.GetNextRowBatch({0, 1}));
  EXPECT_EQ(batch->num_rows(), 3);
  EXPECT_TRUE(old_cursor.Done());
}

TEST_F(TableStoreTest, ReplaceTableUpdatesSchemaAndEvictsStaleTableID) {
  TableStore table_store;
  const uint64_t kOldTableID = 10;
  const uint64_t kOldAliasID = 11;
  const uint64_t kNewTableID = 20;

  table_store.AddTable(table1, "dynamic_table", kOldTableID);
  ASSERT_OK(table_store.AddTableAlias(kOldAliasID, "dynamic_table"));
  ASSERT_OK(table_store.AppendData(kOldTableID, "", MakeRel1ColumnWrapperBatch()));

  auto pinned_old = table_store.GetTableShared("dynamic_table");
  ASSERT_NE(pinned_old, nullptr);
  Table::Cursor old_cursor(pinned_old.get());
  EXPECT_FALSE(old_cursor.Done());

  // Replace with a different schema (rel2: 3 INT64/FLOAT64/INT64 columns).
  auto replacement = Table::Create("dynamic_table", rel2);
  table_store.ReplaceTable(replacement, "dynamic_table", kNewTableID);

  // Stale table IDs must be evicted so appends fail cleanly.
  EXPECT_FALSE(table_store.HasTable(kOldTableID));
  EXPECT_FALSE(table_store.HasTable(kOldAliasID));
  EXPECT_NOT_OK(table_store.AppendData(kOldTableID, "", MakeRel1ColumnWrapperBatch()));
  EXPECT_NOT_OK(table_store.AppendData(kOldAliasID, "", MakeRel1ColumnWrapperBatch()));

  // Relation map and SchemaAsProto reflect the new relation.
  auto rel_map = table_store.GetRelationMap();
  ASSERT_EQ(rel_map->count("dynamic_table"), 1U);
  EXPECT_EQ(rel_map->at("dynamic_table"), rel2);

  schemapb::Schema schema_pb;
  ASSERT_OK(table_store.SchemaAsProto(&schema_pb));
  ASSERT_EQ(schema_pb.relation_map().count("dynamic_table"), 1U);
  EXPECT_EQ(schema_pb.relation_map().at("dynamic_table").columns_size(), 3);

  // New table ID accepts batches matching rel2.
  EXPECT_TRUE(table_store.HasTable(kNewTableID));
  auto new_batch = std::make_unique<types::ColumnWrapperRecordBatch>();
  auto c0 = std::make_shared<types::Int64ValueColumnWrapper>(2);
  auto c1 = std::make_shared<types::Float64ValueColumnWrapper>(2);
  auto c2 = std::make_shared<types::Int64ValueColumnWrapper>(2);
  c0->Clear();
  c0->AppendFromVector(std::vector<types::Int64Value>{1, 2});
  c1->Clear();
  c1->AppendFromVector(std::vector<types::Float64Value>{1.5, 2.5});
  c2->Clear();
  c2->AppendFromVector(std::vector<types::Int64Value>{3, 4});
  new_batch->push_back(c0);
  new_batch->push_back(c1);
  new_batch->push_back(c2);
  ASSERT_OK(table_store.AppendData(kNewTableID, "", std::move(new_batch)));
  EXPECT_EQ(table_store.GetTable("dynamic_table")->GetTableStats().batches_added, 1);

  // Concurrent reader holding pinned_old continues reading old rows safely.
  ASSERT_OK_AND_ASSIGN(auto old_batch, old_cursor.GetNextRowBatch({0, 1}));
  EXPECT_EQ(old_batch->num_rows(), 3);
  EXPECT_TRUE(old_cursor.Done());
}

}  // namespace table_store
}  // namespace px
