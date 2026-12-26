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

#include <string>
#include <string_view>
#include <vector>

#include "src/carnot/planner/compiler/analyzer/restrict_columns_rule.h"
#include "src/carnot/planner/ir/clickhouse_source_ir.h"
#include "src/carnot/planner/ir/map_ir.h"
#include "src/carnot/planner/ir/pattern_match.h"

namespace px {
namespace carnot {
namespace planner {
namespace compiler {

bool IsRestrictedColumn(CompilerState* compiler_state, std::string_view table_name,
                        std::string_view input_col_name) {
  auto set = (*compiler_state->table_names_to_sensitive_columns())[table_name];
  return set.contains(input_col_name);
}

StatusOr<bool> RestrictColumnsRule::Apply(IRNode* ir_node) {
  if (redaction_impl_ == nullptr) {
    return false;
  }
  OperatorIR* src = nullptr;
  std::string table_name;
  if (Match(ir_node, MemorySource())) {
    auto memsrc = static_cast<MemorySourceIR*>(ir_node);
    src = memsrc;
    table_name = memsrc->table_name();
  } else if (Match(ir_node, ClickHouseSource())) {
    auto chsrc = static_cast<ClickHouseSourceIR*>(ir_node);
    src = chsrc;
    table_name = chsrc->table_name();
  } else {
    return false;
  }
  if (!src->is_type_resolved()) {
    return false;
  }
  // Early exit if the table is not in the sensitive tables list.
  // TODO(philkuz) optimize out maps that don't do anything.
  if (!compiler_state_->table_names_to_sensitive_columns()->contains(table_name)) {
    return false;
  }

  PX_ASSIGN_OR_RETURN(auto new_op, redaction_impl_(src, table_name));
  // Update all of src's dependencies to point to the new node.
  for (const auto& dep : src->Children()) {
    if (!dep->IsOperator()) {
      continue;
    }
    if (dep == new_op) {
      continue;
    }
    auto casted_node = static_cast<OperatorIR*>(dep);
    PX_RETURN_IF_ERROR(casted_node->ReplaceParent(src, new_op));
  }

  PX_RETURN_IF_ERROR(PropagateTypeChangesFromNode(src->graph(), new_op, compiler_state_));

  // Insert new node in between the source and the next operator.
  return true;
}

StatusOr<OperatorIR*> RestrictColumnsRule::RedactAllData(OperatorIR* src,
                                                         std::string_view table_name) {
  ColExpressionVector col_exprs;
  for (const auto& input_col_name : src->resolved_table_type()->ColumnNames()) {
    if (IsRestrictedColumn(compiler_state_, table_name, input_col_name)) {
      // Replace column with restricted value.
      PX_ASSIGN_OR_RETURN(StringIR * restricted_ir,
                          src->graph()->CreateNode<StringIR>(src->ast(), "REDACTED"));
      col_exprs.emplace_back(input_col_name, restricted_ir);
      continue;
    }

    // Copy the column otherwise.
    PX_ASSIGN_OR_RETURN(ColumnIR * column_ir,
                        src->graph()->CreateNode<ColumnIR>(src->ast(), input_col_name,
                                                           /*parent_op_idx*/ 0));
    col_exprs.emplace_back(input_col_name, column_ir);
  }
  // Create the new map.
  return src->graph()->CreateNode<MapIR>(src->ast(), src, col_exprs,
                                         /* keep_input_columns */ false);
}

StatusOr<OperatorIR*> RestrictColumnsRule::RedactPIIData(OperatorIR* src,
                                                         std::string_view table_name) {
  ColExpressionVector col_exprs;
  for (const auto& input_col_name : src->resolved_table_type()->ColumnNames()) {
    PX_ASSIGN_OR_RETURN(ColumnIR * column_ir,
                        src->graph()->CreateNode<ColumnIR>(src->ast(), input_col_name,
                                                           /*parent_op_idx*/ 0));
    ExpressionIR* new_col_expr_ir = column_ir;
    if (IsRestrictedColumn(compiler_state_, table_name, input_col_name)) {
      // Replace column with call to px.redact_pii_best_effort.
      PX_ASSIGN_OR_RETURN(
          FuncIR * restricted_ir,
          src->graph()->CreateNode<FuncIR>(
              src->ast(), FuncIR::Op{FuncIR::Opcode::non_op, "", "redact_pii_best_effort"},
              std::vector<ExpressionIR*>{column_ir}));
      new_col_expr_ir = restricted_ir;
    }
    col_exprs.emplace_back(input_col_name, new_col_expr_ir);
  }
  // Create the new map.
  return src->graph()->CreateNode<MapIR>(src->ast(), src, col_exprs,
                                         /* keep_input_columns */ false);
}

}  // namespace compiler
}  // namespace planner
}  // namespace carnot
}  // namespace px
