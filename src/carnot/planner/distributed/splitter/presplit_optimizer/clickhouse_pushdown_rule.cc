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

#include "src/carnot/planner/distributed/splitter/presplit_optimizer/clickhouse_pushdown_rule.h"

#include <cctype>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/strings/substitute.h>

#include "src/carnot/planner/ir/bool_ir.h"
#include "src/carnot/planner/ir/column_ir.h"
#include "src/carnot/planner/ir/filter_ir.h"
#include "src/carnot/planner/ir/float_ir.h"
#include "src/carnot/planner/ir/func_ir.h"
#include "src/carnot/planner/ir/int_ir.h"
#include "src/carnot/planner/ir/limit_ir.h"
#include "src/carnot/planner/ir/map_ir.h"
#include "src/carnot/planner/ir/pattern_match.h"
#include "src/carnot/planner/ir/string_ir.h"

namespace px {
namespace carnot {
namespace planner {
namespace distributed {

namespace {

bool IsSafeSQLIdentifier(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(name[0]);
  if (!std::isalpha(first) && first != '_') {
    return false;
  }
  for (size_t i = 1; i < name.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    if (!std::isalnum(c) && c != '_') {
      return false;
    }
  }
  return true;
}

bool IsPushableColumnType(types::DataType dt) {
  switch (dt) {
    case types::DataType::STRING:
    case types::DataType::INT64:
    case types::DataType::FLOAT64:
    case types::DataType::BOOLEAN:
      return true;
    default:
      return false;
  }
}

std::string EscapeSQLString(std::string_view raw) {
  std::string out;
  out.reserve(raw.size() + 2);
  out.push_back('\'');
  for (unsigned char c : raw) {
    switch (c) {
      case '\'':
        out.append("\\'");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\0':
        out.append("\\0");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        out.push_back(static_cast<char>(c));
        break;
    }
  }
  out.push_back('\'');
  return out;
}

bool ResolvePushableColumn(const ClickHouseSourceIR* src, const TableType* table_type,
                           ExpressionIR* expr, std::string* col_out, types::DataType* dt_out) {
  if (!Match(expr, ColumnNode())) {
    return false;
  }
  auto* col = static_cast<ColumnIR*>(expr);
  const std::string name = col->col_name();
  if (!IsSafeSQLIdentifier(name) || src->IsNullableColumn(name) || !table_type->HasColumn(name)) {
    return false;
  }
  auto col_type_or = table_type->GetColumnType(name);
  if (!col_type_or.ok()) {
    return false;
  }
  auto val_type = std::dynamic_pointer_cast<ValueType>(col_type_or.ConsumeValueOrDie());
  if (val_type == nullptr || !IsPushableColumnType(val_type->data_type())) {
    return false;
  }
  *col_out = name;
  *dt_out = val_type->data_type();
  return true;
}

bool FormatLiteralForType(ExpressionIR* expr, types::DataType target_dt, std::string* lit_out) {
  if (Match(expr, String()) && target_dt == types::DataType::STRING) {
    *lit_out = EscapeSQLString(static_cast<StringIR*>(expr)->str());
    return true;
  }
  if (Match(expr, Int())) {
    const int64_t v = static_cast<IntIR*>(expr)->val();
    if (target_dt == types::DataType::INT64 || target_dt == types::DataType::FLOAT64) {
      *lit_out = absl::StrCat(v);
      return true;
    }
  }
  if (Match(expr, Float()) && target_dt == types::DataType::FLOAT64) {
    const double v = static_cast<FloatIR*>(expr)->val();
    if (!std::isfinite(v)) {
      return false;
    }
    *lit_out = absl::StrFormat("%.17g", v);
    return true;
  }
  if (Match(expr, Bool()) && target_dt == types::DataType::BOOLEAN) {
    *lit_out = static_cast<BoolIR*>(expr)->val() ? "1" : "0";
    return true;
  }
  return false;
}

bool MapComparisonOp(FuncIR::Opcode op, bool reversed, std::string* sql_op) {
  switch (op) {
    case FuncIR::Opcode::eq:
      *sql_op = "=";
      return true;
    case FuncIR::Opcode::neq:
      *sql_op = "!=";
      return true;
    case FuncIR::Opcode::lt:
      *sql_op = reversed ? ">" : "<";
      return true;
    case FuncIR::Opcode::lteq:
      *sql_op = reversed ? ">=" : "<=";
      return true;
    case FuncIR::Opcode::gt:
      *sql_op = reversed ? "<" : ">";
      return true;
    case FuncIR::Opcode::gteq:
      *sql_op = reversed ? "<=" : ">=";
      return true;
    default:
      return false;
  }
}

void SplitConjuncts(ExpressionIR* expr, std::vector<ExpressionIR*>* out) {
  if (Match(expr, Func())) {
    auto* fn = static_cast<FuncIR*>(expr);
    if (fn->opcode() == FuncIR::Opcode::logand && fn->all_args().size() == 2) {
      SplitConjuncts(fn->all_args()[0], out);
      SplitConjuncts(fn->all_args()[1], out);
      return;
    }
  }
  out->push_back(expr);
}

Status RemoveFilterFromGraph(IR* graph, OperatorIR* parent, FilterIR* filter) {
  const std::vector<OperatorIR*> children = filter->Children();
  for (OperatorIR* child : children) {
    PX_RETURN_IF_ERROR(child->ReplaceParent(filter, parent));
  }
  PX_RETURN_IF_ERROR(filter->RemoveParent(parent));
  ExpressionIR* filter_expr = filter->filter_expr();
  if (filter_expr != nullptr) {
    const int64_t expr_id = filter_expr->id();
    PX_RETURN_IF_ERROR(graph->DeleteEdge(filter, filter_expr));
    PX_RETURN_IF_ERROR(graph->DeleteOrphansInSubtree(expr_id));
  }
  return graph->DeleteNode(filter->id());
}

}  // namespace

bool ClickHousePushdownRule::TranslateExpression(const ClickHouseSourceIR* src,
                                                 const TableType* table_type, ExpressionIR* expr,
                                                 std::string* sql_out) {
  std::string col_name;
  types::DataType col_dt = types::DataType::DATA_TYPE_UNKNOWN;
  if (ResolvePushableColumn(src, table_type, expr, &col_name, &col_dt)) {
    if (col_dt == types::DataType::BOOLEAN) {
      *sql_out = absl::Substitute("$0 != 0", col_name);
      return true;
    }
    return false;
  }

  if (Match(expr, Bool())) {
    *sql_out = static_cast<BoolIR*>(expr)->val() ? "1" : "0";
    return true;
  }

  if (!Match(expr, Func())) {
    return false;
  }
  auto* fn = static_cast<FuncIR*>(expr);
  const auto& args = fn->all_args();

  if (fn->opcode() == FuncIR::Opcode::lognot && args.size() == 1) {
    std::string inner;
    if (!TranslateExpression(src, table_type, args[0], &inner)) {
      return false;
    }
    *sql_out = absl::Substitute("NOT ($0)", inner);
    return true;
  }

  if ((fn->opcode() == FuncIR::Opcode::logand || fn->opcode() == FuncIR::Opcode::logor) &&
      args.size() == 2) {
    std::string lhs;
    std::string rhs;
    if (!TranslateExpression(src, table_type, args[0], &lhs) ||
        !TranslateExpression(src, table_type, args[1], &rhs)) {
      return false;
    }
    const char* kw = (fn->opcode() == FuncIR::Opcode::logand) ? "AND" : "OR";
    *sql_out = absl::Substitute("($0) $1 ($2)", lhs, kw, rhs);
    return true;
  }

  if (fn->func_name() == "contains" && args.size() == 2) {
    if (ResolvePushableColumn(src, table_type, args[0], &col_name, &col_dt) &&
        col_dt == types::DataType::STRING && Match(args[1], String())) {
      const std::string& needle = static_cast<StringIR*>(args[1])->str();
      if (needle.empty()) {
        *sql_out = "1";
      } else {
        *sql_out = absl::Substitute("position($0, $1) > 0", col_name, EscapeSQLString(needle));
      }
      return true;
    }
    if (Match(args[0], String()) &&
        ResolvePushableColumn(src, table_type, args[1], &col_name, &col_dt) &&
        col_dt == types::DataType::STRING) {
      const std::string& haystack = static_cast<StringIR*>(args[0])->str();
      if (haystack.empty()) {
        *sql_out = absl::Substitute("$0 = ''", col_name);
      } else {
        *sql_out = absl::Substitute("position($0, $1) > 0", EscapeSQLString(haystack), col_name);
      }
      return true;
    }
    return false;
  }

  if (args.size() == 2) {
    std::string sql_op;
    std::string lit;
    if (ResolvePushableColumn(src, table_type, args[0], &col_name, &col_dt) &&
        MapComparisonOp(fn->opcode(), /*reversed*/ false, &sql_op) &&
        FormatLiteralForType(args[1], col_dt, &lit)) {
      *sql_out = absl::Substitute("$0 $1 $2", col_name, sql_op, lit);
      return true;
    }
    if (ResolvePushableColumn(src, table_type, args[1], &col_name, &col_dt) &&
        MapComparisonOp(fn->opcode(), /*reversed*/ true, &sql_op) &&
        FormatLiteralForType(args[0], col_dt, &lit)) {
      *sql_out = absl::Substitute("$0 $1 $2", col_name, sql_op, lit);
      return true;
    }
  }

  return false;
}

StatusOr<bool> ClickHousePushdownRule::Apply(IRNode* ir_node) {
  if (!Match(ir_node, ClickHouseSource())) {
    return false;
  }
  auto* src = static_cast<ClickHouseSourceIR*>(ir_node);
  if (!src->is_type_resolved()) {
    return false;
  }

  bool changed = false;
  const TableType* src_table_type = src->resolved_table_type().get();

  // Push single-consumer FilterIR chains directly below ClickHouseSourceIR.
  while (src->Children().size() == 1 && Match(src->Children()[0], Filter())) {
    auto* filter = static_cast<FilterIR*>(src->Children()[0]);
    if (filter->parents().size() != 1) {
      break;
    }

    std::vector<ExpressionIR*> conjuncts;
    SplitConjuncts(filter->filter_expr(), &conjuncts);

    bool all_pushed = true;
    for (ExpressionIR* conj : conjuncts) {
      std::string sql_clause;
      if (TranslateExpression(src, src_table_type, conj, &sql_clause)) {
        src->AddPushedWhereClause(sql_clause);
        changed = true;
      } else {
        all_pushed = false;
      }
    }

    if (!all_pushed) {
      // Keep FilterIR in Carnot to evaluate the remaining non-pushable predicates.
      break;
    }

    PX_RETURN_IF_ERROR(RemoveFilterFromGraph(src->graph(), src, filter));
    changed = true;
  }

  // Walk across row-preserving 1:1 MapIRs to find a single-consumer LimitIR.
  OperatorIR* cur = src;
  while (cur->Children().size() == 1 && Match(cur->Children()[0], Map())) {
    if (cur->Children()[0]->parents().size() != 1) {
      break;
    }
    cur = cur->Children()[0];
  }
  if (cur->Children().size() == 1 && Match(cur->Children()[0], Limit())) {
    auto* limit = static_cast<LimitIR*>(cur->Children()[0]);
    if (limit->parents().size() == 1 && limit->limit_value_set() && limit->limit_value() >= 0) {
      int64_t pushed_limit = limit->limit_value();
      if (limit->is_sink_truncation_limit() && pushed_limit < std::numeric_limits<int64_t>::max()) {
        pushed_limit += 1;
      }
      if (!src->HasPushedLimit() || pushed_limit < src->pushed_limit()) {
        src->SetPushedLimit(pushed_limit);
        changed = true;
      }
    }
  }

  return changed;
}

}  // namespace distributed
}  // namespace planner
}  // namespace carnot
}  // namespace px
