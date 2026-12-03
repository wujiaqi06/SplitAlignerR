#include <Rcpp.h>

#include "numeric_policy.h"
#include "splitaligner/fast_c_api.h"
#include "fast_backend_identity.h"
#include "lazy_split_vector.h"

#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <numeric>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// Newick and identifier adapters supply UTF-8 bytes. Mark text when it first
// crosses into R: ordinary std::string wrapping otherwise declares native
// encoding, which breaks joins with the compact UTF-8 split ledger on C hosts.
// This only constructs existing public fields; it does not walk or materialize
// the deferred projected-split vectors.
Rcpp::String utf8_text(const std::string& value) {
  if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    throw std::runtime_error("Text exceeds the R string length limit");
  return Rcpp::String(Rf_mkCharLenCE(
    value.data(), static_cast<int>(value.size()), CE_UTF8));
}

Rcpp::CharacterVector utf8_texts(const std::vector<std::string>& values) {
  Rcpp::CharacterVector out(static_cast<R_xlen_t>(values.size()));
  for (std::size_t i = 0; i < values.size(); ++i)
    out[static_cast<R_xlen_t>(i)] = utf8_text(values[i]);
  return out;
}

Rcpp::CharacterVector utf8_scalar(const std::string& value) {
  Rcpp::CharacterVector out(1);
  out[0] = utf8_text(value);
  return out;
}

struct Node {
  std::vector<int> children;
  std::string label;
  bool tip_was_quoted = false;
  bool has_length = false;
  std::string length_token;
  int branch_number = 0;
};

struct CanonicalSplit {
  std::string key;
  std::vector<std::string> side_a;
  std::vector<std::string> side_b;
};

class NewickParser {
 public:
  explicit NewickParser(std::string text, bool allow_unary = false)
    : text_(std::move(text)), allow_unary_(allow_unary) {}

  int parse() {
    skip_trivia();
    if (at_end()) {
      fail("empty tree string");
    }
    const int root = parse_subtree();
    skip_trivia();
    expect(';');
    skip_trivia();
    if (!at_end()) {
      fail("extra content after the terminating semicolon");
    }
    return root;
  }

  const std::vector<Node>& nodes() const {
    return nodes_;
  }

  int annotation_count() const {
    return annotation_count_;
  }

 private:
  std::string text_;
  std::size_t position_ = 0;
  std::vector<Node> nodes_;
  int annotation_count_ = 0;
  std::size_t depth_ = 0;
  bool allow_unary_ = false;

  bool at_end() const {
    return position_ >= text_.size();
  }

  char peek() const {
    return at_end() ? '\0' : text_[position_];
  }

  [[noreturn]] void fail(const std::string& message) const {
    throw std::runtime_error(
      "Newick parse error at byte " + std::to_string(position_) +
      ": " + message
    );
  }

  void expect(char expected) {
    if (peek() != expected) {
      const std::string actual = at_end()
        ? "end of input"
        : std::string("'") + peek() + "'";
      fail(std::string("expected '") + expected + "' but found " + actual);
    }
    ++position_;
  }

  void skip_comment() {
    expect('[');
    int depth = 1;
    while (!at_end() && depth > 0) {
      const char ch = text_[position_++];
      if (ch == '[') {
        ++depth;
      } else if (ch == ']') {
        --depth;
      }
    }
    if (depth != 0) {
      fail("unterminated annotation block");
    }
    ++annotation_count_;
  }

  void skip_trivia() {
    bool advanced = true;
    while (advanced) {
      advanced = false;
      while (!at_end() &&
             std::isspace(static_cast<unsigned char>(peek())) != 0) {
        ++position_;
        advanced = true;
      }
      if (peek() == '[') {
        skip_comment();
        advanced = true;
      }
    }
  }

  bool begins_label() const {
    if (at_end()) {
      return false;
    }
    const char ch = peek();
    return ch != ':' && ch != ',' && ch != ')' && ch != '(' &&
      ch != ';' && ch != '[';
  }

  std::string parse_quoted_label() {
    const char quote = peek();
    ++position_;
    std::string label;
    while (!at_end()) {
      const char ch = text_[position_++];
      if (ch != quote) {
        label.push_back(ch);
        continue;
      }
      if (!at_end() && peek() == quote) {
        label.push_back(quote);
        ++position_;
        continue;
      }
      return label;
    }
    fail("unterminated quoted label");
  }

  std::string parse_unquoted_token() {
    const std::size_t start = position_;
    while (!at_end()) {
      const char ch = peek();
      if (std::isspace(static_cast<unsigned char>(ch)) != 0 ||
          ch == ':' || ch == ',' || ch == '(' || ch == ')' ||
          ch == ';' || ch == '[' || ch == ']') {
        break;
      }
      ++position_;
    }
    return text_.substr(start, position_ - start);
  }

  std::string parse_label(bool required) {
    std::string label;
    if (peek() == '\'' || peek() == '"') {
      label = parse_quoted_label();
    } else if (begins_label()) {
      label = parse_unquoted_token();
    }
    if (required && label.empty()) {
      fail("missing terminal taxon label");
    }
    return label;
  }

  std::string parse_branch_token() {
    const std::string token = parse_unquoted_token();
    if (token.empty()) {
      fail("missing branch-length token after ':'");
    }
    return token;
  }

  int parse_subtree() {
    if (++depth_ > 4096U) fail("tree nesting exceeds 4096");
    skip_trivia();
    Node node;

    if (peek() == '(') {
      ++position_;
      node.children.push_back(parse_subtree());
      while (true) {
        skip_trivia();
        if (peek() == ')') break;
        if (peek() != ',') {
          const std::string actual = at_end() ? "end of input" :
            std::string("'") + peek() + "'";
          fail("expected ',' or ')' but found " + actual);
        }
        ++position_;
        node.children.push_back(parse_subtree());
      }
      if (!allow_unary_ && node.children.size() < 2U) {
        fail("an internal node must contain at least two children");
      }
      skip_trivia();
      expect(')');
      skip_trivia();
      node.label = parse_label(false);
    } else {
      node.tip_was_quoted = peek() == '\'' || peek() == '"';
      node.label = parse_label(true);
    }

    skip_trivia();
    if (peek() == ':') {
      ++position_;
      skip_trivia();
      node.length_token = parse_branch_token();
      node.has_length = true;
    }
    skip_trivia();

    if (nodes_.size() >= static_cast<std::size_t>(std::numeric_limits<int>::max()))
      fail("tree has too many nodes for R integer indices");
    nodes_.push_back(std::move(node));
    --depth_;
    return static_cast<int>(nodes_.size()) - 1;
  }
};

void collect_leaf_nodes(const std::vector<Node>& nodes, int node_index,
                        std::vector<int>& output) {
  const Node& node = nodes[node_index];
  if (node.children.empty()) {
    output.push_back(node_index);
    return;
  }
  for (int child : node.children) {
    collect_leaf_nodes(nodes, child, output);
  }
}

void collect_internal_postorder(const std::vector<Node>& nodes, int node_index,
                                int root_index, std::vector<int>& output) {
  const Node& node = nodes[node_index];
  for (int child : node.children) {
    collect_internal_postorder(nodes, child, root_index, output);
  }
  if (!node.children.empty() && node_index != root_index) {
    output.push_back(node_index);
  }
}

std::string join(const std::vector<std::string>& values,
                 const std::string& separator) {
  std::ostringstream out;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i > 0U) {
      out << separator;
    }
    out << values[i];
  }
  return out.str();
}

bool legacy_safe_label(const std::string& label) {
  return label.find('|') == std::string::npos &&
    label.find("..") == std::string::npos &&
    label.find(':') == std::string::npos &&
    !label.empty() && label.front() != '.' && label.back() != '.';
}

std::string hex_encode(const std::string& value) {
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (unsigned char byte : value) {
    out << std::setw(2) << static_cast<unsigned int>(byte);
  }
  return out.str();
}

std::string structured_set_key(const std::vector<std::string>& taxa) {
  std::vector<std::string> encoded;
  encoded.reserve(taxa.size());
  for (const std::string& taxon : taxa) {
    encoded.push_back(hex_encode(taxon));
  }
  std::sort(encoded.begin(), encoded.end());
  return "HS1:" + join(encoded, ",");
}

CanonicalSplit canonical_split(std::vector<std::string> left,
                               std::vector<std::string> right) {
  std::sort(left.begin(), left.end());
  std::sort(right.begin(), right.end());
  bool legacy_safe = true;
  for (const std::string& label : left) {
    legacy_safe = legacy_safe && legacy_safe_label(label);
  }
  for (const std::string& label : right) {
    legacy_safe = legacy_safe && legacy_safe_label(label);
  }

  std::string left_key;
  std::string right_key;
  std::string prefix;
  if (legacy_safe) {
    left_key = join(left, "..");
    right_key = join(right, "..");
  } else {
    left_key = structured_set_key(left);
    right_key = structured_set_key(right);
    prefix = "HX1:";
  }

  if (left_key <= right_key) {
    return {prefix + left_key + "||" + right_key, left, right};
  }
  return {prefix + right_key + "||" + left_key, right, left};
}


using Bits = std::vector<uint64_t>;
using ReferenceHandle = std::unique_ptr<saf_reference, decltype(&saf_reference_destroy)>;
using SupportHandle = std::unique_ptr<saf_support, decltype(&saf_support_destroy)>;
using CoverageHandle = std::unique_ptr<saf_coverage, decltype(&saf_coverage_destroy)>;
using MappingHandle = std::unique_ptr<saf_mapping, decltype(&saf_mapping_destroy)>;

void fast_check(saf_status status) {
  if (status != SAF_OK) {
    const std::string message = saf_last_error();
    throw std::runtime_error("SplitAlignerFast: " + message);
  }
}

template <typename T, typename Query>
std::vector<T> fast_query(Query query) {
  std::size_t count = 0;
  fast_check(query(nullptr, 0, &count));
  std::vector<T> result(count);
  fast_check(query(result.data(), result.size(), &count));
  if (count != result.size()) throw std::runtime_error("SplitAlignerFast query size changed");
  return result;
}

void node_arrays(const std::vector<Node>& nodes, int root,
                 const std::map<std::string, std::size_t>& taxon_ids,
                 std::vector<int64_t>& parent, std::vector<int64_t>& taxon) {
  parent.assign(nodes.size(), -1);
  taxon.assign(nodes.size(), -1);
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    for (int child : nodes[i].children) parent[static_cast<std::size_t>(child)] = i;
    if (nodes[i].children.empty()) taxon[i] = taxon_ids.at(nodes[i].label);
  }
  parent[static_cast<std::size_t>(root)] = -1;
}

Bits taxa_bits(const std::vector<std::string>& labels,
               const std::map<std::string, std::size_t>& ids, std::size_t words) {
  Bits bits(words, 0);
  for (const auto& label : labels) {
    const std::size_t id = ids.at(label);
    bits[id / 64] |= uint64_t(1) << (id % 64);
  }
  return bits;
}

CanonicalSplit display_split(const Bits& side, const Bits& coverage,
                             const std::vector<std::string>& taxa) {
  std::vector<std::string> left, right;
  for (std::size_t i = 0; i < taxa.size(); ++i) {
    const uint64_t bit = uint64_t(1) << (i % 64);
    if (!(coverage[i / 64] & bit)) continue;
    ((side[i / 64] & bit) ? left : right).push_back(taxa[i]);
  }
  return canonical_split(std::move(left), std::move(right));
}

std::size_t bit_count(uint64_t value) {
  std::size_t result = 0;
  while (value) { value &= value - 1; ++result; }
  return result;
}

struct PreparedReference {
  ReferenceHandle handle{nullptr, saf_reference_destroy};
  saf_reference_info info{};
  std::vector<std::string> taxa;
  std::map<std::string, std::size_t> taxon_ids;
  std::vector<std::size_t> native_to_r;
  std::vector<std::size_t> r_to_native;
  std::vector<Bits> legacy_side_a;
  // Only internal display edges get a support label. Aliases at a binary
  // representation root point to the same primitive row.
  std::vector<int> display_row;
  std::vector<Node> display_nodes;
  int display_root = -1;
  Rcpp::List species;
};

Rcpp::DataFrame diagnostic_table(int reference_lengths, int root_lengths,
                                 int internal_labels, int annotations,
                                 int multifurcations, int duplicate_aliases) {
  return Rcpp::DataFrame::create(
    Rcpp::Named("code") = Rcpp::CharacterVector::create(
      "IGNORED_REFERENCE_BRANCH_LENGTH",
      "IGNORED_ROOT_LENGTH",
      "IGNORED_INTERNAL_LABEL",
      "IGNORED_ANNOTATION_BLOCK",
      "MULTIFURCATING_REFERENCE_NODE",
      "DUPLICATE_UNROOTED_SPLIT_ALIAS"
    ),
    Rcpp::Named("severity") = Rcpp::CharacterVector::create(
      "INFO", "INFO", "INFO", "INFO", "INFO", "INFO"
    ),
    Rcpp::Named("count") = Rcpp::IntegerVector::create(
      reference_lengths, root_lengths, internal_labels, annotations,
      multifurcations, duplicate_aliases
    ),
    Rcpp::Named("message") = Rcpp::CharacterVector::create(
      "Reference-tree branch lengths were parsed and intentionally ignored",
      "A representation-root length was parsed and intentionally ignored",
      "Internal labels/support values were parsed and intentionally ignored",
      "Bracket annotation blocks were parsed and intentionally ignored",
      "Reference multifurcations were retained without binary refinement",
      "Equivalent root-representation edges share one unrooted coordinate"
    ),
    Rcpp::Named("stringsAsFactors") = false
  );
}

PreparedReference prepare_reference(std::string newick) {
  NewickParser parser(std::move(newick));
  const int root_index = parser.parse();
  std::vector<Node> nodes = parser.nodes();

  std::vector<int> leaf_nodes;
  collect_leaf_nodes(nodes, root_index, leaf_nodes);
  if (leaf_nodes.size() < 2U) {
    Rcpp::stop("Species tree must contain at least two terminal taxa.");
  }

  std::set<std::string> seen_tips;
  Rcpp::CharacterVector tip_labels(leaf_nodes.size());
  for (std::size_t i = 0; i < leaf_nodes.size(); ++i) {
    const std::string& label = nodes[leaf_nodes[i]].label;
    if (!seen_tips.insert(label).second) {
      Rcpp::stop("Duplicate terminal taxon `%s`.", label);
    }
    // The R input adapter supplies UTF-8 bytes, including on native C hosts.
    tip_labels[i] = utf8_text(label);
    nodes[leaf_nodes[i]].branch_number = static_cast<int>(i) + 1;
  }

  std::vector<int> internal_nodes;
  collect_internal_postorder(nodes, root_index, root_index, internal_nodes);
  int branch_counter = static_cast<int>(leaf_nodes.size());
  for (int node_index : internal_nodes) {
    nodes[node_index].branch_number = ++branch_counter;
  }

  PreparedReference prepared;
  prepared.taxa.assign(seen_tips.begin(), seen_tips.end());
  std::string universe = "SplitAlignerR-UTF8-dictionary-v1";
  for (std::size_t i = 0; i < prepared.taxa.size(); ++i) {
    prepared.taxon_ids.emplace(prepared.taxa[i], i);
    universe += ":" + std::to_string(prepared.taxa[i].size()) + ":" + prepared.taxa[i];
  }
  std::vector<int64_t> parent, taxon;
  node_arrays(nodes, root_index, prepared.taxon_ids, parent, taxon);
  saf_reference* raw = nullptr;
  fast_check(saf_reference_create(prepared.taxa.size(), universe.c_str(),
                                 parent.data(), taxon.data(), nodes.size(), &raw));
  prepared.handle.reset(raw);
  fast_check(saf_reference_get_info(raw, &prepared.info));
  const Bits whole = taxa_bits(prepared.taxa, prepared.taxon_ids, prepared.info.n_words);
  struct AxisRecord {
    std::size_t native_id;
    std::vector<std::size_t> sources;
    CanonicalSplit split;
  };
  std::vector<AxisRecord> axis;
  int duplicate_aliases = 0;
  for (std::size_t a = 0; a < prepared.info.n_axes; ++a) {
    Bits bits = fast_query<uint64_t>([&](auto x, auto n, auto c) {
      return saf_reference_axis(raw, a, x, n, c, nullptr);
    });
    auto sources = fast_query<std::size_t>([&](auto x, auto n, auto c) {
      return saf_reference_sources(raw, a, x, n, c);
    });
    std::sort(sources.begin(), sources.end(), [&](std::size_t x, std::size_t y) {
      return nodes[x].branch_number < nodes[y].branch_number;
    });
    if (sources.empty()) throw std::runtime_error("Reference axis has no source");
    duplicate_aliases += static_cast<int>(sources.size()) - 1;
    axis.push_back({a, std::move(sources), display_split(bits, whole, prepared.taxa)});
  }
  std::sort(axis.begin(), axis.end(), [&](const AxisRecord& x, const AxisRecord& y) {
    return nodes[x.sources.front()].branch_number < nodes[y.sources.front()].branch_number;
  });
  prepared.native_to_r.resize(axis.size());
  prepared.r_to_native.resize(axis.size());
  prepared.legacy_side_a.resize(axis.size());
  prepared.display_row.assign(nodes.size(), -1);
  const R_xlen_t coordinate_count = static_cast<R_xlen_t>(axis.size());
  Rcpp::CharacterVector coordinate_id(coordinate_count);
  Rcpp::CharacterVector canonical_keys(coordinate_count);
  Rcpp::CharacterVector branch_type(coordinate_count);
  Rcpp::CharacterVector alias_text(coordinate_count);
  Rcpp::IntegerVector side_a_size(coordinate_count);
  Rcpp::IntegerVector side_b_size(coordinate_count);
  Rcpp::List side_a_taxa(coordinate_count);
  Rcpp::List side_b_taxa(coordinate_count);
  Rcpp::List primitive_aliases(coordinate_count);
  Rcpp::CharacterVector note(coordinate_count);

  for (R_xlen_t i = 0; i < coordinate_count; ++i) {
    const AxisRecord& record = axis[static_cast<std::size_t>(i)];
    const Node& winner = nodes[record.sources.front()];
    const std::size_t row = static_cast<std::size_t>(i);
    prepared.native_to_r[record.native_id] = row;
    prepared.r_to_native[row] = record.native_id;
    prepared.legacy_side_a[row] = taxa_bits(record.split.side_a, prepared.taxon_ids,
                                          prepared.info.n_words);
    std::vector<std::string> aliases;
    for (std::size_t source : record.sources) {
      aliases.push_back("B" + std::to_string(nodes[source].branch_number));
      if (!winner.children.empty())
        prepared.display_row[source] = static_cast<int>(row);
    }
    coordinate_id[i] = "B" + std::to_string(winner.branch_number);
    canonical_keys[i] = utf8_text(record.split.key);
    branch_type[i] = winner.children.empty() ? "terminal" : "internal";
    alias_text[i] = join(aliases, "|");
    side_a_size[i] = static_cast<int>(record.split.side_a.size());
    side_b_size[i] = static_cast<int>(record.split.side_b.size());
    side_a_taxa[i] = utf8_texts(record.split.side_a);
    side_b_taxa[i] = utf8_texts(record.split.side_b);
    primitive_aliases[i] = Rcpp::wrap(aliases);
    note[i] = aliases.size() > 1U
      ? "lowest B alias retained for duplicate unrooted split"
      : "";
  }
  side_a_taxa.attr("class") = "AsIs";
  side_b_taxa.attr("class") = "AsIs";
  primitive_aliases.attr("class") = "AsIs";

  int reference_lengths = 0;
  int internal_labels = 0;
  int multifurcations = 0;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    if (static_cast<int>(i) != root_index && nodes[i].has_length) {
      ++reference_lengths;
    }
    if (!nodes[i].children.empty() && !nodes[i].label.empty()) {
      ++internal_labels;
    }
    const std::size_t graph_degree = nodes[i].children.size() +
      (static_cast<int>(i) == root_index ? 0U : 1U);
    if (!nodes[i].children.empty() && graph_degree > 3U) {
      ++multifurcations;
    }
  }
  const int root_lengths = nodes[root_index].has_length ? 1 : 0;
  const int root_degree = static_cast<int>(nodes[root_index].children.size());

  Rcpp::DataFrame coordinates = Rcpp::DataFrame::create(
    Rcpp::Named("coordinate_id") = coordinate_id,
    Rcpp::Named("canonical_split") = canonical_keys,
    Rcpp::Named("branch_type") = branch_type,
    Rcpp::Named("primitive_alias_text") = alias_text,
    Rcpp::Named("side_a_size") = side_a_size,
    Rcpp::Named("side_b_size") = side_b_size,
    Rcpp::Named("side_a_taxa") = side_a_taxa,
    Rcpp::Named("side_b_taxa") = side_b_taxa,
    Rcpp::Named("primitive_aliases") = primitive_aliases,
    Rcpp::Named("note") = note,
    Rcpp::Named("stringsAsFactors") = false
  );

  prepared.species = Rcpp::List::create(
    Rcpp::Named("valid") = true,
    Rcpp::Named("tip_labels") = tip_labels,
    Rcpp::Named("coordinates") = coordinates,
    Rcpp::Named("diagnostics") = diagnostic_table(
      reference_lengths, root_lengths, internal_labels,
      parser.annotation_count(), multifurcations, duplicate_aliases
    ),
    Rcpp::Named("metadata") = Rcpp::List::create(
      Rcpp::Named("tip_count") = static_cast<int>(leaf_nodes.size()),
      Rcpp::Named("node_count") = static_cast<int>(nodes.size()),
      Rcpp::Named("primitive_alias_count") = branch_counter,
      Rcpp::Named("coordinate_count") = static_cast<int>(axis.size()),
      Rcpp::Named("root_degree") = root_degree,
      Rcpp::Named("branch_identity") = "canonical_unrooted_split",
      Rcpp::Named("split_key_schema") =
        "SplitAligner-canonical-split-key-v2"
    )
  );
  prepared.display_nodes = std::move(nodes);
  prepared.display_root = root_index;
  return prepared;
}

// Render against the actual reference display nodes, retaining tip quoting,
// original numeric length tokens (including the root length), and child order.
// Input support labels and comments were never part of the coordinate identity.
std::string render_support_newick(const PreparedReference& ref,
                                  const Rcpp::NumericVector& percent) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::setprecision(std::numeric_limits<double>::max_digits10);
  struct Frame { int node; std::size_t next_child; };
  std::vector<Frame> stack{{ref.display_root, 0}};
  while (!stack.empty()) {
    auto& frame = stack.back();
    const Node& node = ref.display_nodes[frame.node];
    if (frame.next_child < node.children.size()) {
      out << (frame.next_child == 0 ? '(' : ',');
      const int child = node.children[frame.next_child++];
      stack.push_back({child, 0});
      continue;
    }
    if (node.children.empty()) {
      if (!node.tip_was_quoted && node.label.find('\'') == std::string::npos) {
        out << node.label;
      } else {
        out << '\'';
        for (const char ch : node.label) {
          if (ch == '\'') out << '\'';
          out << ch;
        }
        out << '\'';
      }
    } else {
      out << ')';
      const int row = ref.display_row[frame.node];
      if (row >= 0 && !R_IsNA(percent[row])) out << percent[row];
    }
    if (node.has_length && splitaligner::validate_numeric_token(node.length_token).accepted)
      out << ':' << node.length_token;
    stack.pop_back();
  }
  out << ';';
  return out.str();
}

Rcpp::DataFrame reference_support_table(const PreparedReference& ref,
                                        saf_support* support) {
  auto counts = fast_query<saf_support_count>([&](auto out, auto cap, auto n) {
    return saf_support_read(support, out, cap, n);
  });
  if (counts.size() != ref.r_to_native.size())
    throw std::runtime_error("SplitAlignerFast support count/coordinate mismatch");
  const auto n = static_cast<R_xlen_t>(counts.size());
  // The entry point already restricts gene_count to INT_MAX, so every
  // observation count here fits exactly in an R integer.
  Rcpp::IntegerVector valid(n), structural(n), fused(n), dec(n), rec(n), absent(n);
  Rcpp::NumericVector fraction(n, NA_REAL), percent(n, NA_REAL);
  for (R_xlen_t i = 0; i < n; ++i) {
    const auto& c = counts[ref.r_to_native[i]];
    valid[i] = static_cast<int>(c.n_valid_topologies);
    structural[i] = static_cast<int>(c.n_struct);
    fused[i] = static_cast<int>(c.n_fused);
    dec[i] = static_cast<int>(c.n_dec);
    rec[i] = static_cast<int>(c.n_rec);
    absent[i] = static_cast<int>(c.n_not_recovered);
    if (c.n_dec > 0) {
      fraction[i] = static_cast<double>(c.n_rec) / c.n_dec;
      percent[i] = 100.0 * static_cast<double>(c.n_rec) / c.n_dec;
    }
  }
  const Rcpp::DataFrame coordinates = Rcpp::as<Rcpp::DataFrame>(ref.species["coordinates"]);
  return Rcpp::DataFrame::create(
    Rcpp::Named("coordinate_id") = coordinates["coordinate_id"],
    Rcpp::Named("branch_type") = coordinates["branch_type"],
    Rcpp::Named("n_valid_topologies") = valid,
    Rcpp::Named("n_struct") = structural,
    Rcpp::Named("n_fused") = fused,
    Rcpp::Named("n_dec") = dec,
    Rcpp::Named("n_rec") = rec,
    Rcpp::Named("n_not_recovered") = absent,
    Rcpp::Named("support_fraction") = fraction,
    Rcpp::Named("support_percent") = percent,
    Rcpp::Named("stringsAsFactors") = false
  );
}

}  // namespace

// [[Rcpp::export]]
Rcpp::CharacterVector cpp_support_newick(std::string reference_newick,
                               Rcpp::NumericVector support_percent) {
  const auto ref = prepare_reference(std::move(reference_newick));
  const Rcpp::DataFrame coordinates = Rcpp::as<Rcpp::DataFrame>(ref.species["coordinates"]);
  const Rcpp::CharacterVector ids = coordinates["coordinate_id"];
  if (support_percent.size() != ids.size() || Rf_isNull(support_percent.attr("names")))
    Rcpp::stop("support_percent must be named and aligned to the primitive coordinates.");
  const Rcpp::CharacterVector names = support_percent.names();
  for (R_xlen_t i = 0; i < ids.size(); ++i) {
    if (names[i] != ids[i])
      Rcpp::stop("support_percent names must match reference coordinate_id in order.");
    const double p = support_percent[i];
    if (!R_IsNA(p) && (!std::isfinite(p) || p < 0.0 || p > 100.0))
      Rcpp::stop("support_percent must be between 0 and 100 or NA.");
  }
  return utf8_scalar(render_support_newick(ref, support_percent));
}

// [[Rcpp::export]]
Rcpp::List cpp_validate_species_tree(std::string newick) {
  return prepare_reference(std::move(newick)).species;
}

// Parsing and input-local B labels only. S4 deliberately does not call
// prepare_reference(), saf_reference_create(), or any split mapping operation.
// [[Rcpp::export]]
Rcpp::List cpp_s4_parse_tree(std::string newick, bool reference) {
  // An explicitly retained original root can be unary after pruning. S3/S4
  // need that real stem edge; the split-mapper parser remains strict.
  NewickParser parser(std::move(newick), true);
  const int root = parser.parse();
  auto nodes = parser.nodes();
  std::vector<int> leaves, internal;
  collect_leaf_nodes(nodes, root, leaves);
  collect_internal_postorder(nodes, root, root, internal);
  if (leaves.size() < 2U) Rcpp::stop("S4 trees require at least two terminal taxa.");
  std::set<std::string> seen;
  int branch = 0;
  for (int leaf : leaves) {
    if (!seen.insert(nodes[leaf].label).second)
      Rcpp::stop("Duplicate terminal taxon `%s`.", nodes[leaf].label.c_str());
    nodes[leaf].branch_number = ++branch;
  }
  for (int node : internal) nodes[node].branch_number = ++branch;
  const auto n = static_cast<R_xlen_t>(nodes.size());
  Rcpp::IntegerVector parent(n, 0), source(n);
  Rcpp::CharacterVector labels(n), ids(n), status(n, "missing_branch_length");
  Rcpp::LogicalVector tip(n);
  Rcpp::NumericVector lengths(n, NA_REAL);
  for (R_xlen_t i = 0; i < n; ++i) {
    const auto& node = nodes[static_cast<std::size_t>(i)];
    labels[i] = utf8_text(node.label);
    tip[i] = node.children.empty();
    source[i] = static_cast<int>(i);
    ids[i] = i == root ? "" : "B" + std::to_string(node.branch_number);
    for (int child : node.children) parent[child] = static_cast<int>(i) + 1;
    // Reference lengths and the display-root length do not define edges.
    if (reference || i == root || !node.has_length) continue;
    const auto checked = splitaligner::validate_numeric_token(node.length_token);
    if (checked.accepted) {
      lengths[i] = checked.value;
      status[i] = "finite_numeric";
    } else if (checked.classification == "software_failure_marker" ||
               checked.classification == "missing") {
      status[i] = "software_failure_marker";
    } else {
      Rcpp::stop("Rejected branch-length token `%s` (%s): %s.",
                 node.length_token.c_str(), checked.classification.c_str(),
                 checked.diagnostic.c_str());
    }
  }
  return Rcpp::List::create(
    Rcpp::Named("parent") = parent, Rcpp::Named("labels") = labels,
    Rcpp::Named("tip") = tip, Rcpp::Named("branch_id") = ids,
    Rcpp::Named("lengths") = lengths, Rcpp::Named("numeric_status") = status,
    Rcpp::Named("root") = root + 1, Rcpp::Named("source_nodes") = source
  );
}

namespace {

struct GeneSplitEvidence {
  std::string source_nodes;
  bool numeric_available = false;
  double numeric_value = NA_REAL;
  std::string numeric_status = "missing_branch_length";
};

struct GeneDiagnostics {
  int root_lengths = 0;
  int internal_labels = 0;
  int annotations = 0;
  int multifurcations = 0;
  int missing_lengths = 0;
  int failure_markers = 0;
  int negative_lengths = 0;
  int duplicate_split_aliases = 0;
  int fixed_topology_mismatches = 0;
};

struct PrimitiveResult {
  std::string source_nodes;
  std::size_t projection_index = SAF_NONE;
  int side_a_size = 0;
  int side_b_size = 0;
  std::string state;
  std::string reason_code;
  std::string composite_id;
  bool numeric_available = false;
  double numeric_value = NA_REAL;
  std::string numeric_status = "not_applicable";
};

struct CompositeResult {
  std::string source_nodes;
  std::string coordinate_id;
  std::size_t projection_index = SAF_NONE;
  std::vector<int> member_indices;
  std::string recovery_status;
  bool numeric_available = false;
  double numeric_value = NA_REAL;
  std::string numeric_status = "not_applicable";
};

struct OneGeneResult {
  std::string gene_id;
  std::vector<std::string> retained_taxa;
  // Keep compact taxon membership, not all projected taxon-name strings.
  // Ledger text is reconstructed on demand from this mask and the reference.
  Bits coverage;
  std::vector<PrimitiveResult> primitive;
  std::vector<CompositeResult> composites;
  GeneDiagnostics diagnostics;
};

struct ParsedGene {
  std::set<std::string> tips;
  std::vector<int64_t> parent, taxon;
  std::vector<double> lengths;
  std::vector<uint8_t> valid;
  std::vector<uint8_t> numeric_kind; // 0 missing, 1 finite, 2 software failure
  Bits coverage;
  GeneDiagnostics diagnostics;
};

std::string composite_id_from_members(
    const std::vector<int>& member_indices,
    const std::vector<std::string>& coordinate_ids) {
  std::vector<std::string> members;
  members.reserve(member_indices.size());
  for (int member : member_indices) {
    members.push_back(coordinate_ids[static_cast<std::size_t>(member)]);
  }
  return "F[" + join(members, "|") + "]";
}

std::string retained_taxa_key(const std::vector<std::string>& taxa) {
  std::ostringstream key;
  key << "RT1:" << taxa.size();
  for (const std::string& taxon : taxa) {
    key << ":" << taxon.size() << ":" << taxon;
  }
  return key.str();
}

ParsedGene parse_gene_tree(const std::string& newick,
                           const std::string& gene_id,
                           const PreparedReference& reference) {
  NewickParser parser(newick);
  const int root_index = parser.parse();
  const auto& nodes = parser.nodes();
  ParsedGene output;
  output.diagnostics.annotations = parser.annotation_count();
  for (const auto& node : nodes) {
    if (!node.children.empty()) continue;
    if (!output.tips.insert(node.label).second)
      Rcpp::stop("Gene tree `%s` contains duplicate terminal taxon `%s`.",
                 gene_id.c_str(), node.label.c_str());
    if (!reference.taxon_ids.count(node.label))
      Rcpp::stop("Gene tree `%s` contains taxon `%s`, which is absent from the species tree.",
                 gene_id.c_str(), node.label.c_str());
  }
  if (output.tips.size() < 2)
    Rcpp::stop("Gene tree `%s` must contain at least two terminal taxa.", gene_id.c_str());
  node_arrays(nodes, root_index, reference.taxon_ids, output.parent, output.taxon);
  output.coverage = taxa_bits(std::vector<std::string>(output.tips.begin(), output.tips.end()),
                              reference.taxon_ids, reference.info.n_words);
  output.lengths.assign(nodes.size(), 0);
  output.valid.assign(nodes.size(), 0);
  output.numeric_kind.assign(nodes.size(), 0);
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const Node& node = nodes[i];
    if (!node.children.empty() && !node.label.empty()) ++output.diagnostics.internal_labels;
    if (!node.children.empty() && node.children.size() + (int(i) == root_index ? 0 : 1) > 3)
      ++output.diagnostics.multifurcations;
    if (int(i) == root_index) {
      if (node.has_length) ++output.diagnostics.root_lengths;
      continue;
    }
    if (!node.has_length) { ++output.diagnostics.missing_lengths; continue; }
    const auto checked = splitaligner::validate_numeric_token(node.length_token);
    if (checked.accepted) {
      output.lengths[i] = checked.value;
      output.valid[i] = 1;
      output.numeric_kind[i] = 1;
      if (checked.is_negative) ++output.diagnostics.negative_lengths;
    } else if (checked.classification == "software_failure_marker" || checked.classification == "missing") {
      output.numeric_kind[i] = 2;
      ++output.diagnostics.failure_markers;
    } else {
      Rcpp::stop("Gene tree `%s` has rejected branch-length token `%s` (%s): %s.",
                 gene_id.c_str(), node.length_token.c_str(), checked.classification.c_str(),
                 checked.diagnostic.c_str());
    }
  }
  return output;
}

struct PreparedCoverage {
  CoverageHandle handle{nullptr, saf_coverage_destroy};
  saf_coverage_info info{};
  std::vector<std::size_t> axis_to_projection;
  std::vector<uint8_t> structural, eligible;
  std::vector<std::vector<int>> members;
  std::vector<std::size_t> display_order;
  std::vector<int> side_a_size, side_b_size;
};

std::shared_ptr<PreparedCoverage> prepare_coverage(const PreparedReference& reference,
                                                  const Bits& mask) {
  auto out = std::make_shared<PreparedCoverage>();
  saf_coverage* raw = nullptr;
  fast_check(saf_coverage_create(reference.handle.get(), mask.data(), mask.size(), &raw));
  out->handle.reset(raw);
  fast_check(saf_coverage_get_info(raw, &out->info));
  out->axis_to_projection.resize(reference.info.n_axes);
  out->structural.resize(reference.info.n_axes);
  out->eligible.resize(reference.info.n_axes);
  fast_check(saf_coverage_axes(raw, out->axis_to_projection.data(), out->structural.data(),
                              out->eligible.data(), reference.info.n_axes));
  std::size_t retained = 0;
  for (uint64_t word : mask) retained += bit_count(word);
  for (const auto& side : reference.legacy_side_a) {
    std::size_t count = 0;
    for (std::size_t w = 0; w < mask.size(); ++w) count += bit_count(side[w] & mask[w]);
    out->side_a_size.push_back(static_cast<int>(count));
    out->side_b_size.push_back(static_cast<int>(retained - count));
  }
  std::vector<std::pair<std::string, std::size_t>> fused_display_order;
  for (std::size_t g = 0; g < out->info.n_projections; ++g) {
    auto native_members = fast_query<std::size_t>([&](auto x, auto n, auto c) {
      return saf_coverage_members(raw, g, x, n, c);
    });
    std::vector<int> members;
    for (std::size_t a : native_members) members.push_back(reference.native_to_r.at(a));
    std::sort(members.begin(), members.end());
    out->members.push_back(std::move(members));
    if (out->members.back().size() == 1) {
      // Primitive results are emitted later in the fixed B-axis order.
      out->display_order.push_back(g);
    } else {
      const Bits bits = fast_query<uint64_t>([&](auto x, auto n, auto c) {
        return saf_coverage_projection(raw, g, x, n, c, nullptr);
      });
      // Only the active-composite ledger exposes this presentation order.
      // Expand these few keys temporarily, never every singleton projection.
      fused_display_order.emplace_back(display_split(bits, mask, reference.taxa).key, g);
    }
  }
  std::sort(fused_display_order.begin(), fused_display_order.end());
  for (const auto& item : fused_display_order) out->display_order.push_back(item.second);
  return out;
}

R_xlen_t split_backing_bytes(std::size_t rows, std::size_t words) {
  const auto limit = static_cast<std::size_t>(R_XLEN_T_MAX);
  if (words > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
      (words != 0 && rows > limit / 8 / words)) {
    throw std::runtime_error("Compact projected-split backing exceeds the R vector limit");
  }
  return static_cast<R_xlen_t>(rows * words * 8);
}

void pack_split_bits(Rcpp::RawVector& output, std::size_t row,
                     const Bits& bits, std::size_t words) {
  if (bits.size() != words) {
    throw std::runtime_error("Inconsistent compact projected-split word count");
  }
  const std::size_t start = row * words * 8;
  for (std::size_t w = 0; w < words; ++w) {
    for (unsigned int b = 0; b < 8; ++b) {
      output[static_cast<R_xlen_t>(start + w * 8 + b)] =
        static_cast<Rbyte>((bits[w] >> (8 * b)) & uint64_t(0xff));
    }
  }
}

Rcpp::List split_backing(const PreparedReference& reference,
                        const std::vector<OneGeneResult>& genes) {
  const std::size_t primitive_count = reference.legacy_side_a.size();
  if (primitive_count > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
      genes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    throw std::runtime_error("Compact projected-split dimensions exceed the R integer limit");
  }
  const std::size_t words = (reference.taxa.size() + 63) / 64;
  Rcpp::RawVector sides(split_backing_bytes(primitive_count, words));
  Rcpp::RawVector coverage(split_backing_bytes(genes.size(), words));
  Rcpp::CharacterVector taxa(static_cast<R_xlen_t>(reference.taxa.size()));
  for (std::size_t i = 0; i < reference.taxa.size(); ++i) {
    const auto& label = reference.taxa[i];
    if (label.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
      throw std::runtime_error("Taxon label exceeds the R string length limit");
    // The private serialized dictionary records the parser's UTF-8 bytes
    // explicitly, independent of the native encoding on a later reader host.
    taxa[static_cast<R_xlen_t>(i)] = Rf_mkCharLenCE(
      label.data(), static_cast<int>(label.size()), CE_UTF8);
  }
  for (std::size_t i = 0; i < primitive_count; ++i)
    pack_split_bits(sides, i, reference.legacy_side_a[i], words);
  for (std::size_t i = 0; i < genes.size(); ++i)
    pack_split_bits(coverage, i, genes[i].coverage, words);
  return Rcpp::List::create(
    Rcpp::Named("taxa") = taxa,
    Rcpp::Named("reference_bits") = sides,
    Rcpp::Named("coverage_bits") = coverage,
    Rcpp::Named("words") = static_cast<int>(words),
    Rcpp::Named("n_primitives") = static_cast<int>(primitive_count),
    Rcpp::Named("n_genes") = static_cast<int>(genes.size())
  );
}

struct NativeValues {
  std::vector<double> values;
  std::vector<uint8_t> valid;
  explicit NativeValues(std::size_t count) : values(count), valid(count) {}
  saf_value_buffer buffer() { return {values.data(), valid.data(), values.size()}; }
};

Rcpp::DataFrame gene_diagnostic_table(
    const std::vector<OneGeneResult>& genes) {
  static const std::vector<std::string> codes = {
    "IGNORED_GENE_ROOT_LENGTH",
    "IGNORED_INTERNAL_LABEL",
    "IGNORED_ANNOTATION_BLOCK",
    "MULTIFURCATING_GENE_NODE",
    "MISSING_BRANCH_LENGTH",
    "SOFTWARE_FAILURE_MARKER",
    "NEGATIVE_BRANCH_LENGTH",
    "DUPLICATE_GENE_SPLIT_ALIAS",
    "FIXED_TOPOLOGY_MISMATCH"
  };
  static const std::vector<std::string> messages = {
    "Representation-root lengths were parsed and intentionally ignored",
    "Internal labels/support values were parsed and intentionally ignored",
    "Bracket annotation blocks were parsed and intentionally ignored",
    "Gene-tree multifurcations were retained without binary refinement",
    "Recovered topology has branch-length evidence missing on one or more edges",
    "Recognized software failure markers were kept as unavailable numeric evidence",
    "Finite negative values were retained but are outside the nonnegative theorem scope",
    "Equivalent root-representation edges were combined as one unrooted split",
    "A fixed-mode projected coordinate was not recovered by the supplied topology"
  };

  const R_xlen_t row_count = static_cast<R_xlen_t>(
    genes.size() * codes.size()
  );
  Rcpp::CharacterVector gene_id(row_count);
  Rcpp::CharacterVector code(row_count);
  Rcpp::CharacterVector severity(row_count);
  Rcpp::IntegerVector count(row_count);
  Rcpp::CharacterVector message(row_count);
  R_xlen_t row = 0;
  for (const OneGeneResult& gene : genes) {
    const std::vector<int> counts = {
      gene.diagnostics.root_lengths,
      gene.diagnostics.internal_labels,
      gene.diagnostics.annotations,
      gene.diagnostics.multifurcations,
      gene.diagnostics.missing_lengths,
      gene.diagnostics.failure_markers,
      gene.diagnostics.negative_lengths,
      gene.diagnostics.duplicate_split_aliases,
      gene.diagnostics.fixed_topology_mismatches
    };
    for (std::size_t i = 0; i < codes.size(); ++i, ++row) {
      gene_id[row] = utf8_text(gene.gene_id);
      code[row] = codes[i];
      severity[row] = codes[i] == "FIXED_TOPOLOGY_MISMATCH"
        ? "ERROR" : (codes[i] == "NEGATIVE_BRANCH_LENGTH" ? "WARNING" : "INFO");
      count[row] = counts[i];
      message[row] = messages[i];
    }
  }
  return Rcpp::DataFrame::create(
    Rcpp::Named("gene_id") = gene_id,
    Rcpp::Named("code") = code,
    Rcpp::Named("severity") = severity,
    Rcpp::Named("count") = count,
    Rcpp::Named("message") = message,
    Rcpp::Named("stringsAsFactors") = false
  );
}

}  // namespace

// [[Rcpp::export]]
Rcpp::List cpp_align_branches(std::string species_newick,
                              Rcpp::CharacterVector gene_newicks,
                              Rcpp::CharacterVector gene_ids,
                              std::string mode) {
  if (mode != "free" && mode != "fixed") {
    Rcpp::stop("`mode` must be `free` or `fixed`.");
  }
  if (gene_newicks.size() == 0) {
    Rcpp::stop("At least one gene tree is required.");
  }
  if (gene_newicks.size() > std::numeric_limits<int>::max())
    Rcpp::stop("Too many gene trees for R matrix dimensions.");
  if (gene_newicks.size() != gene_ids.size()) {
    Rcpp::stop("Gene-tree text and identifier vectors must have equal length.");
  }

  std::set<std::string> seen_gene_ids;
  for (R_xlen_t i = 0; i < gene_ids.size(); ++i) {
    if (Rcpp::CharacterVector::is_na(gene_ids[i])) {
      Rcpp::stop("Gene identifiers must not be missing.");
    }
    const std::string id = Rf_translateCharUTF8(STRING_ELT(gene_ids, i));
    if (id.empty()) {
      Rcpp::stop("Gene identifiers must not be empty.");
    }
    if (!seen_gene_ids.insert(id).second) {
      Rcpp::stop("Duplicate gene identifier `%s`.", id.c_str());
    }
  }

  PreparedReference reference = prepare_reference(species_newick);
  saf_support* raw_support = nullptr;
  fast_check(saf_support_create(reference.handle.get(), "gene", "alignment", &raw_support));
  SupportHandle support(raw_support, saf_support_destroy);
  Rcpp::List species = reference.species;
  const Rcpp::DataFrame primitive_coordinates =
    Rcpp::as<Rcpp::DataFrame>(species["coordinates"]);
  const Rcpp::CharacterVector coordinate_id_r =
    primitive_coordinates["coordinate_id"];
  const std::vector<std::string> coordinate_ids =
    Rcpp::as<std::vector<std::string>>(coordinate_id_r);
  const std::size_t primitive_count = coordinate_ids.size();
  std::map<Bits, std::shared_ptr<PreparedCoverage>> coverage_cache;
  std::deque<Bits> coverage_fifo;

  std::vector<OneGeneResult> genes;
  genes.reserve(static_cast<std::size_t>(gene_newicks.size()));
  std::map<std::string, std::vector<int>> composite_definitions;

  for (R_xlen_t gene_index = 0; gene_index < gene_newicks.size(); ++gene_index) {
    if (gene_index % 64 == 0) Rcpp::checkUserInterrupt();
    if (Rcpp::CharacterVector::is_na(gene_newicks[gene_index])) {
      Rcpp::stop("Gene-tree Newick strings must not be missing.");
    }
    const std::string gene_id = Rf_translateCharUTF8(
      STRING_ELT(gene_ids, gene_index));
    const std::string gene_newick =
      Rcpp::as<std::string>(gene_newicks[gene_index]);
    ParsedGene parsed = parse_gene_tree(gene_newick, gene_id, reference);
    try {
    auto cached = coverage_cache.find(parsed.coverage);
    std::shared_ptr<PreparedCoverage> coverage;
    if (cached != coverage_cache.end()) {
      coverage = cached->second;
    } else {
      coverage = prepare_coverage(reference, parsed.coverage);
      if (coverage_cache.size() == 64) {
        coverage_cache.erase(coverage_fifo.front());
        coverage_fifo.pop_front();
      }
      coverage_cache.emplace(parsed.coverage, coverage);
      coverage_fifo.push_back(parsed.coverage);
    }
    saf_mapping* raw = nullptr;
    fast_check(saf_mapping_create(coverage->handle.get(), parsed.parent.data(),
                                  parsed.taxon.data(), parsed.parent.size(), &raw));
    MappingHandle mapping(raw, saf_mapping_destroy);
    fast_check(saf_support_update(support.get(), raw));
    saf_mapping_info info{};
    fast_check(saf_mapping_get_info(raw, &info));
    std::vector<char> states(primitive_count);
    fast_check(saf_mapping_states(raw, states.data(), states.size()));
    auto projection_to_gene = fast_query<std::size_t>([&](auto x, auto n, auto c) {
      return saf_mapping_projection_to_gene(raw, x, n, c);
    });
    NativeValues primitive_values(primitive_count), projection_values(info.n_projections),
                 edge_values(info.n_gene_splits);
    // Check all gene edges, including unmatched root aliases, as the old adapter did.
    fast_check(saf_mapping_apply(raw, parsed.lengths.data(), parsed.valid.data(),
                                 parsed.lengths.size(), primitive_values.buffer(),
                                 projection_values.buffer(), edge_values.buffer()));
    std::vector<GeneSplitEvidence> evidence(info.n_gene_splits);
    for (std::size_t e = 0; e < info.n_gene_splits; ++e) {
      auto sources = fast_query<std::size_t>([&](auto x, auto n, auto c) {
        return saf_mapping_gene_sources(raw, e, x, n, c);
      });
      parsed.diagnostics.duplicate_split_aliases += static_cast<int>(sources.size()) - 1;
      auto& value = evidence[e];
      for (const auto source : sources) {
        if (!value.source_nodes.empty()) value.source_nodes += ",";
        value.source_nodes += std::to_string(source);
      }
      value.numeric_available = edge_values.valid[e] != 0;
      value.numeric_value = value.numeric_available ? edge_values.values[e] : NA_REAL;
      value.numeric_status = value.numeric_available ? "finite_numeric" : "missing_branch_length";
      if (!value.numeric_available)
        for (std::size_t source : sources)
          if (parsed.numeric_kind.at(source) == 2) value.numeric_status = "software_failure_marker";
    }

    OneGeneResult gene;
    gene.gene_id = gene_id;
    gene.retained_taxa.assign(parsed.tips.begin(), parsed.tips.end());
    gene.coverage = parsed.coverage;
    gene.diagnostics = parsed.diagnostics;
    gene.primitive.resize(primitive_count);
    for (std::size_t i = 0; i < primitive_count; ++i) {
      auto& result = gene.primitive[i];
      result.side_a_size = coverage->side_a_size[i];
      result.side_b_size = coverage->side_b_size[i];
      const std::size_t a = reference.r_to_native[i];
      if (states[a] == 'S') {
        result.state = "NA_struct";
        result.reason_code = "PROJECTED_SIDE_EMPTY";
      } else {
        result.projection_index = coverage->axis_to_projection[a];
        (void)coverage->members.at(result.projection_index);
      }
    }
    for (std::size_t g : coverage->display_order) {
      const auto& members = coverage->members[g];
      const std::size_t edge = projection_to_gene[g];
      const bool recovered = edge != SAF_NONE;
      if (!recovered && mode == "fixed") ++gene.diagnostics.fixed_topology_mismatches;
      if (members.size() > 1) {
        const std::string composite_id = composite_id_from_members(members, coordinate_ids);
        composite_definitions[composite_id] = members;
        CompositeResult composite;
        composite.coordinate_id = composite_id;
        composite.projection_index = g;
        composite.member_indices = members;
        if (!recovered) {
          composite.recovery_status = "unrecovered";
          composite.numeric_status = "not_recovered";
        } else {
          composite.numeric_available = projection_values.valid[g] != 0;
          composite.numeric_value = composite.numeric_available ? projection_values.values[g] : NA_REAL;
          composite.source_nodes = evidence.at(edge).source_nodes;
          composite.numeric_status = evidence.at(edge).numeric_status;
          composite.recovery_status = composite.numeric_available
            ? "recovered_numeric" : "recovered_numeric_unavailable";
        }
        gene.composites.push_back(std::move(composite));
        for (int member : members) {
          if (states[reference.r_to_native[member]] != 'F')
            throw std::runtime_error("Fast composite state/member inconsistency");
          auto& result = gene.primitive[member];
          result.composite_id = composite_id;
          result.state = "NA_fuse";
          result.reason_code = "COMPOSITE_COORDINATE";
          result.numeric_status = "composite_coordinate_only";
        }
      } else {
        const std::size_t member = members.at(0);
        const std::size_t a = reference.r_to_native[member];
        auto& result = gene.primitive[member];
        if (!recovered) {
          if (states[a] != 'U') throw std::runtime_error("Fast absent singleton state inconsistency");
          result.state = "NA_topo";
          result.reason_code = "PROJECTED_SPLIT_NOT_RECOVERED";
          result.numeric_status = "not_recovered";
        } else {
          if (states[a] != 'D') throw std::runtime_error("Fast recovered singleton state inconsistency");
          result.state = "mapped";
          result.reason_code = "PROJECTED_SPLIT_RECOVERED";
          result.numeric_available = primitive_values.valid[a] != 0;
          result.numeric_value = result.numeric_available ? primitive_values.values[a] : NA_REAL;
          result.source_nodes = evidence.at(edge).source_nodes;
          result.numeric_status = evidence.at(edge).numeric_status;
        }
      }
    }
    genes.push_back(std::move(gene));
    } catch (const std::exception& error) {
      throw std::runtime_error("Gene tree `" + gene_id + "`: " + error.what());
    }
  }

  std::vector<std::pair<std::string, std::vector<int>>> composites(
    composite_definitions.begin(), composite_definitions.end()
  );
  std::sort(composites.begin(), composites.end(), [](const auto& a,
                                                     const auto& b) {
    return a.second < b.second;
  });
  std::map<std::string, std::size_t> composite_column;
  for (std::size_t i = 0; i < composites.size(); ++i) {
    composite_column[composites[i].first] = primitive_count + i;
  }

  const R_xlen_t gene_count = static_cast<R_xlen_t>(genes.size());
  const R_xlen_t numeric_column_count = static_cast<R_xlen_t>(
    primitive_count + composites.size()
  );
  Rcpp::CharacterMatrix state_matrix(
    gene_count, static_cast<R_xlen_t>(primitive_count)
  );
  Rcpp::NumericMatrix numeric_matrix(gene_count, numeric_column_count);
  std::fill(numeric_matrix.begin(), numeric_matrix.end(), NA_REAL);
  Rcpp::CharacterVector matrix_gene_ids(gene_count);
  Rcpp::CharacterVector state_columns(static_cast<R_xlen_t>(primitive_count));
  Rcpp::CharacterVector numeric_columns(numeric_column_count);
  for (std::size_t i = 0; i < primitive_count; ++i) {
    state_columns[static_cast<R_xlen_t>(i)] = coordinate_ids[i];
    numeric_columns[static_cast<R_xlen_t>(i)] = coordinate_ids[i];
  }
  for (std::size_t i = 0; i < composites.size(); ++i) {
    numeric_columns[static_cast<R_xlen_t>(primitive_count + i)] =
      composites[i].first;
  }

  for (R_xlen_t gene_index = 0; gene_index < gene_count; ++gene_index) {
    const OneGeneResult& gene = genes[static_cast<std::size_t>(gene_index)];
    matrix_gene_ids[gene_index] = utf8_text(gene.gene_id);
    for (std::size_t i = 0; i < primitive_count; ++i) {
      const PrimitiveResult& result = gene.primitive[i];
      state_matrix(gene_index, static_cast<R_xlen_t>(i)) = result.state;
      if (result.numeric_available) {
        numeric_matrix(gene_index, static_cast<R_xlen_t>(i)) =
          result.numeric_value;
      }
    }
    for (const CompositeResult& result : gene.composites) {
      if (result.numeric_available) {
        numeric_matrix(
          gene_index,
          static_cast<R_xlen_t>(composite_column[result.coordinate_id])
        ) = result.numeric_value;
      }
    }
  }
  state_matrix.attr("dimnames") = Rcpp::List::create(
    matrix_gene_ids, state_columns
  );
  numeric_matrix.attr("dimnames") = Rcpp::List::create(
    matrix_gene_ids, numeric_columns
  );

  const R_xlen_t ledger_rows = static_cast<R_xlen_t>(
    genes.size() * primitive_count
  );
  Rcpp::List compact_splits = split_backing(reference, genes);
  Rcpp::CharacterVector ledger_gene(ledger_rows);
  Rcpp::CharacterVector ledger_coordinate(ledger_rows);
  Rcpp::IntegerVector ledger_split_gene(ledger_rows);
  Rcpp::IntegerVector ledger_split_primitive(ledger_rows, NA_INTEGER);
  Rcpp::IntegerVector ledger_a(ledger_rows);
  Rcpp::IntegerVector ledger_b(ledger_rows);
  Rcpp::CharacterVector ledger_state(ledger_rows);
  Rcpp::CharacterVector ledger_reason(ledger_rows);
  Rcpp::CharacterVector ledger_composite(ledger_rows, NA_STRING);
  Rcpp::LogicalVector ledger_numeric_available(ledger_rows);
  Rcpp::NumericVector ledger_numeric_value(ledger_rows, NA_REAL);
  Rcpp::CharacterVector ledger_numeric_status(ledger_rows);
  Rcpp::CharacterVector ledger_sources(ledger_rows, NA_STRING);
  R_xlen_t ledger_row = 0;
  for (std::size_t gi = 0; gi < genes.size(); ++gi) {
    const OneGeneResult& gene = genes[gi];
    for (std::size_t i = 0; i < primitive_count; ++i, ++ledger_row) {
      const PrimitiveResult& result = gene.primitive[i];
      ledger_gene[ledger_row] = utf8_text(gene.gene_id);
      ledger_coordinate[ledger_row] = coordinate_ids[i];
      ledger_split_gene[ledger_row] = static_cast<int>(gi);
      if (result.projection_index != SAF_NONE) {
        ledger_split_primitive[ledger_row] = static_cast<int>(i);
      }
      ledger_a[ledger_row] = result.side_a_size;
      ledger_b[ledger_row] = result.side_b_size;
      ledger_state[ledger_row] = result.state;
      ledger_reason[ledger_row] = result.reason_code;
      if (!result.composite_id.empty()) {
        ledger_composite[ledger_row] = result.composite_id;
      }
      ledger_numeric_available[ledger_row] = result.numeric_available;
      if (result.numeric_available) {
        ledger_numeric_value[ledger_row] = result.numeric_value;
      }
      ledger_numeric_status[ledger_row] = result.numeric_status;
      if (!result.source_nodes.empty()) ledger_sources[ledger_row] = result.source_nodes;
    }
  }
  Rcpp::CharacterVector ledger_split(splitaligner_lazy::make(
    compact_splits, ledger_split_gene, ledger_split_primitive));
  Rcpp::DataFrame state_ledger = Rcpp::DataFrame::create(
    Rcpp::Named("gene_id") = ledger_gene,
    Rcpp::Named("coordinate_id") = ledger_coordinate,
    Rcpp::Named("projected_split") = ledger_split,
    Rcpp::Named("projected_side_a_size") = ledger_a,
    Rcpp::Named("projected_side_b_size") = ledger_b,
    Rcpp::Named("state") = ledger_state,
    Rcpp::Named("reason_code") = ledger_reason,
    Rcpp::Named("composite_id") = ledger_composite,
    Rcpp::Named("numeric_available") = ledger_numeric_available,
    Rcpp::Named("numeric_value") = ledger_numeric_value,
    Rcpp::Named("numeric_status") = ledger_numeric_status,
    Rcpp::Named("source_nodes") = ledger_sources,
    Rcpp::Named("stringsAsFactors") = false
  );

  std::size_t composite_ledger_size = 0;
  for (const OneGeneResult& gene : genes) {
    composite_ledger_size += gene.composites.size();
  }
  const R_xlen_t composite_rows = static_cast<R_xlen_t>(
    composite_ledger_size
  );
  Rcpp::CharacterVector composite_gene(composite_rows);
  Rcpp::CharacterVector composite_id(composite_rows);
  Rcpp::IntegerVector composite_split_gene(composite_rows);
  Rcpp::IntegerVector composite_split_primitive(composite_rows);
  Rcpp::CharacterVector composite_recovery(composite_rows);
  Rcpp::LogicalVector composite_numeric_available(composite_rows);
  Rcpp::NumericVector composite_numeric_value(composite_rows, NA_REAL);
  Rcpp::CharacterVector composite_numeric_status(composite_rows);
  Rcpp::CharacterVector composite_sources(composite_rows, NA_STRING);
  R_xlen_t composite_row = 0;
  for (std::size_t gi = 0; gi < genes.size(); ++gi) {
    const OneGeneResult& gene = genes[gi];
    for (const CompositeResult& result : gene.composites) {
      composite_gene[composite_row] = utf8_text(gene.gene_id);
      composite_id[composite_row] = result.coordinate_id;
      if (result.member_indices.empty())
        throw std::runtime_error("Composite has no original member for projected-split evidence");
      composite_split_gene[composite_row] = static_cast<int>(gi);
      composite_split_primitive[composite_row] = result.member_indices.front();
      composite_recovery[composite_row] = result.recovery_status;
      composite_numeric_available[composite_row] = result.numeric_available;
      if (result.numeric_available) {
        composite_numeric_value[composite_row] = result.numeric_value;
      }
      composite_numeric_status[composite_row] = result.numeric_status;
      if (!result.source_nodes.empty()) composite_sources[composite_row] = result.source_nodes;
      ++composite_row;
    }
  }
  Rcpp::CharacterVector composite_split(splitaligner_lazy::make(
    compact_splits, composite_split_gene, composite_split_primitive));
  Rcpp::DataFrame composite_ledger = Rcpp::DataFrame::create(
    Rcpp::Named("gene_id") = composite_gene,
    Rcpp::Named("composite_id") = composite_id,
    Rcpp::Named("projected_split") = composite_split,
    Rcpp::Named("recovery_status") = composite_recovery,
    Rcpp::Named("numeric_available") = composite_numeric_available,
    Rcpp::Named("numeric_value") = composite_numeric_value,
    Rcpp::Named("numeric_status") = composite_numeric_status,
    Rcpp::Named("source_nodes") = composite_sources,
    Rcpp::Named("stringsAsFactors") = false
  );

  const R_xlen_t definition_rows = static_cast<R_xlen_t>(composites.size());
  Rcpp::CharacterVector definition_id(definition_rows);
  Rcpp::IntegerVector definition_count(definition_rows);
  Rcpp::CharacterVector definition_text(definition_rows);
  Rcpp::List definition_members(definition_rows);
  for (R_xlen_t i = 0; i < definition_rows; ++i) {
    const auto& definition = composites[static_cast<std::size_t>(i)];
    std::vector<std::string> members;
    for (int member : definition.second) {
      members.push_back(coordinate_ids[static_cast<std::size_t>(member)]);
    }
    definition_id[i] = definition.first;
    definition_count[i] = static_cast<int>(members.size());
    definition_text[i] = join(members, "|");
    definition_members[i] = Rcpp::wrap(members);
  }
  definition_members.attr("class") = "AsIs";
  Rcpp::DataFrame composite_coordinates = Rcpp::DataFrame::create(
    Rcpp::Named("coordinate_id") = definition_id,
    Rcpp::Named("coordinate_type") = Rcpp::CharacterVector(
      definition_rows, "composite"
    ),
    Rcpp::Named("member_count") = definition_count,
    Rcpp::Named("member_text") = definition_text,
    Rcpp::Named("primitive_members") = definition_members,
    Rcpp::Named("stringsAsFactors") = false
  );

  Rcpp::CharacterVector provenance_gene(gene_count);
  Rcpp::IntegerVector provenance_count(gene_count);
  Rcpp::CharacterVector provenance_key(gene_count);
  Rcpp::List provenance_taxa(gene_count);
  for (R_xlen_t i = 0; i < gene_count; ++i) {
    const OneGeneResult& gene = genes[static_cast<std::size_t>(i)];
    provenance_gene[i] = utf8_text(gene.gene_id);
    provenance_count[i] = static_cast<int>(gene.retained_taxa.size());
    provenance_key[i] = utf8_text(retained_taxa_key(gene.retained_taxa));
    provenance_taxa[i] = utf8_texts(gene.retained_taxa);
  }
  provenance_taxa.attr("class") = "AsIs";
  Rcpp::DataFrame gene_provenance = Rcpp::DataFrame::create(
    Rcpp::Named("gene_id") = provenance_gene,
    Rcpp::Named("retained_taxon_count") = provenance_count,
    Rcpp::Named("retained_taxa_key") = provenance_key,
    Rcpp::Named("retained_taxa") = provenance_taxa,
    Rcpp::Named("stringsAsFactors") = false
  );

  const auto support_table = reference_support_table(reference, support.get());
  const Rcpp::NumericVector support_percent = support_table["support_percent"];
  return Rcpp::List::create(
    Rcpp::Named("state_matrix") = state_matrix,
    Rcpp::Named("numeric_matrix") = numeric_matrix,
    Rcpp::Named("state_ledger") = state_ledger,
    Rcpp::Named("primitive_coordinates") = primitive_coordinates,
    Rcpp::Named("composite_coordinates") = composite_coordinates,
    Rcpp::Named("composite_ledger") = composite_ledger,
    Rcpp::Named("gene_provenance") = gene_provenance,
    Rcpp::Named("diagnostics") = gene_diagnostic_table(genes),
    Rcpp::Named("species_tree") = species,
    Rcpp::Named("conventions") = Rcpp::List::create(
      Rcpp::Named("branch_identity") = "canonical_unrooted_split",
      Rcpp::Named("root_treatment") = "representation_only",
      Rcpp::Named("degree2_policy") = "suppress_by_projected_edge_grouping",
      Rcpp::Named("multifurcation_policy") = "retain_actual_edges_only",
      Rcpp::Named("terminal_policy") =
        "retained_terminal_split_never_NA_topo",
      Rcpp::Named("state_numeric_independence") = true,
      Rcpp::Named("numeric_policy") = "finite-double-v1",
      Rcpp::Named("ordering") = "deterministic_B_then_member_order",
      Rcpp::Named("retained_taxa_key_schema") =
        "length-prefixed-UTF8-bytes-RT1"
    ),
    Rcpp::Named("metadata") = Rcpp::List::create(
      Rcpp::Named("core_version") = SAF_R_CORE_VERSION,
      Rcpp::Named("schema_version") = "1.0.0",
      Rcpp::Named("mode") = mode,
      Rcpp::Named("gene_count") = static_cast<int>(genes.size()),
      Rcpp::Named("primitive_coordinate_count") =
        static_cast<int>(primitive_count),
      Rcpp::Named("composite_coordinate_count") =
        static_cast<int>(composites.size()),
      Rcpp::Named("state_schema") = "single-tree-state-v1",
      Rcpp::Named("numeric_policy") = "finite-double-v1",
      Rcpp::Named("split_key_schema") =
        "SplitAligner-canonical-split-key-v2",
      Rcpp::Named("retained_taxa_key_schema") =
        "length-prefixed-UTF8-bytes-RT1",
      Rcpp::Named("production_core") = "SplitAlignerFast exact-bitset C ABI 2",
      Rcpp::Named("backend_name") = "SplitAlignerFast",
      Rcpp::Named("backend_abi") = 2,
      Rcpp::Named("backend_source_commit") = SAF_R_SOURCE_COMMIT
    ),
    Rcpp::Named("support_table") = support_table,
    Rcpp::Named("support_newick") = utf8_scalar(render_support_newick(reference, support_percent))
  );
}
