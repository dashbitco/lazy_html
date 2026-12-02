#include <algorithm>
#include <charconv>
#include <chrono>
#include <erl_nif.h>
#include <fine.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>
#include <variant>

#include <lexbor/css/css.h>
#include <lexbor/dom/dom.h>
#include <lexbor/encoding/decode.h>
#include <lexbor/html/html.h>
#include <lexbor/selectors/selectors.h>

namespace lazy_html {

// Ensures the given cleanup function is executed when the guard goes
// out of scope.
class ScopeGuard {
public:
  ScopeGuard(std::function<void()> fun) : fun(fun), active(true) {}

  ~ScopeGuard() {
    if (active) {
      fun();
    }
  }

  void deactivate() { active = false; }

private:
  std::function<void()> fun;
  bool active;
};

namespace atoms {
auto ElixirLazyHTML = fine::Atom("Elixir.LazyHTML");
auto comment = fine::Atom("comment");
auto resource = fine::Atom("resource");
} // namespace atoms

struct DocumentRef {
  lxb_html_document_t *document;
  bool is_fragment;

  DocumentRef(lxb_html_document_t *document, bool is_fragment)
      : document(document), is_fragment(is_fragment) {}

  ~DocumentRef() { lxb_html_document_destroy(this->document); }
};

struct LazyHTML {
  std::shared_ptr<DocumentRef> document_ref;
  std::vector<lxb_dom_node_t *> nodes;
  bool from_selector;

  LazyHTML(std::shared_ptr<DocumentRef> document_ref,
           std::vector<lxb_dom_node_t *> nodes, bool from_selector)
      : document_ref(document_ref), nodes(nodes), from_selector(from_selector) {
  }
};

FINE_RESOURCE(LazyHTML);

struct ExLazyHTML {
  fine::ResourcePtr<LazyHTML> resource;

  ExLazyHTML() {}
  ExLazyHTML(fine::ResourcePtr<LazyHTML> resource) : resource(resource) {}

  static constexpr auto module = &atoms::ElixirLazyHTML;

  static constexpr auto fields() {
    return std::make_tuple(
        std::make_tuple(&ExLazyHTML::resource, &atoms::resource));
  }
};

ERL_NIF_TERM make_new_binary(ErlNifEnv *env, size_t size,
                             const unsigned char *data) {
  // Lexbor can return a null pointer for empty data.
  auto bytes = size == 0 ? "" : reinterpret_cast<const char *>(data);
  return fine::make_new_binary(env, bytes, size);
}

// Tracks how many bytes a lexbor memory pool has handed out. The pool
// only appends chunks and only ever grows the last one, so the lengths of
// earlier chunks are summed once as the pool moves past them.
class PoolUsage {
public:
  PoolUsage(lexbor_mem_t *mem) : mem(mem), last(mem->chunk) {
    for (auto chunk = last->prev; chunk != NULL; chunk = chunk->prev) {
      before_last += chunk->length;
    }
  }

  uint64_t bytes() {
    while (last != mem->chunk) {
      before_last += last->length;
      last = last->next;
    }

    return before_last + last->length;
  }

private:
  lexbor_mem_t *mem;
  lexbor_mem_chunk_t *last;
  uint64_t before_last = 0;
};

// Tracks the memory taken by the names a lexbor hash interns. The parser
// never removes entries, so the pools only grow when the number of entries
// changes and are summed again only then.
class HashUsage {
public:
  HashUsage(lexbor_hash_t *hash)
      : entries(hash->entries), entries_pool(entries->mem),
        keys_pool(hash->mraw->mem), allocated(entries->allocated),
        total(entries_pool.bytes() + keys_pool.bytes()) {}

  uint64_t bytes() {
    if (entries->allocated != allocated) {
      allocated = entries->allocated;
      total = entries_pool.bytes() + keys_pool.bytes();
    }

    return total;
  }

private:
  lexbor_dobject_t *entries;
  PoolUsage entries_pool;
  PoolUsage keys_pool;
  size_t allocated;
  uint64_t total;
};

// Tracks the memory taken by a document's nodes, attributes and text, and
// by the tag and attribute names it interns. The parser adds no names to the
// document's namespace and prefix hashes, since the namespaces and prefixes
// HTML uses are all predefined. Documents created while parsing a fragment
// share these with their owner document.
class DocumentMemory {
public:
  DocumentMemory(lxb_dom_document_t *document)
      : nodes(document->mraw->mem), text(document->text->mem),
        tags(document->tags), attrs(document->attrs) {}

  uint64_t bytes() {
    return nodes.bytes() + text.bytes() + tags.bytes() + attrs.bytes();
  }

private:
  PoolUsage nodes;
  PoolUsage text;
  HashUsage tags;
  HashUsage attrs;
};

// Returns whether a linked list of attributes is longer than max.
template <typename T> bool more_than(T *attr, uint64_t max) {
  for (uint64_t count = 0; attr != NULL; attr = attr->next) {
    if (++count > max) {
      return true;
    }
  }

  return false;
}

// Wraps the tree builder's token callback and stops tokenizing once a limit
// is exceeded. Tree construction walks the stack of open elements for many
// tokens, so the depth limit bounds the work per token. A single token can
// also create many nodes, for example when reopening formatting elements, so
// the memory limit bounds what the document takes. The tree builder compares
// every attribute it adds to an element with the ones the element already
// has, so the attribute limit bounds the work per attribute. The time limit
// is checked every 64 tokens.
class ParseLimits {
public:
  enum class Exceeded {
    none,
    depth,
    memory,
    attributes,
    merged_attributes,
    timeout
  };

  ParseLimits(lxb_html_document_t *document, std::optional<uint64_t> max_open,
              std::optional<uint64_t> max_memory,
              std::optional<uint64_t> max_attributes,
              std::optional<uint64_t> timeout)
      : parser(static_cast<lxb_html_parser_t *>(document->dom_document.parser)),
        callback(parser->tkz->callback_token_done),
        ctx(parser->tkz->callback_token_ctx), max_open(max_open),
        max_memory(max_memory), max_attributes(max_attributes),
        memory(&document->dom_document), initial_memory(memory.bytes()) {
    if (timeout) {
      deadline = std::chrono::steady_clock::now() +
                 std::chrono::milliseconds(*timeout);
    }

    lxb_html_tokenizer_callback_token_done_set(parser->tkz, check, this);
  }

  ~ParseLimits() {
    lxb_html_tokenizer_callback_token_done_set(parser->tkz, callback, ctx);
  }

  ParseLimits(const ParseLimits &) = delete;
  ParseLimits &operator=(const ParseLimits &) = delete;

  Exceeded exceeded = Exceeded::none;

private:
  static lxb_html_token_t *check(lxb_html_tokenizer_t *tkz,
                                 lxb_html_token_t *token, void *ctx) {
    auto limits = static_cast<ParseLimits *>(ctx);
    auto merges_attributes = false;

    // Reading the clock on every token adds about a fifth to the time
    // tag-dense HTML takes to parse, so it's read every 64 tokens.
    if (limits->deadline && ++limits->tokens % 64 == 0 &&
        std::chrono::steady_clock::now() > *limits->deadline) {
      limits->exceeded = Exceeded::timeout;
      return NULL;
    }

    // Doctype tokens keep their name and identifiers as attributes.
    if (limits->max_attributes && token->tag_id != LXB_TAG__EM_DOCTYPE) {
      if (more_than(token->attr_first, *limits->max_attributes)) {
        limits->exceeded = Exceeded::attributes;
        return NULL;
      }

      // The tree builder adds the attributes of another <html> or <body>
      // start tag to the element that is already open.
      merges_attributes =
          (token->type & LXB_HTML_TOKEN_TYPE_CLOSE) == 0 &&
          (token->tag_id == LXB_TAG_HTML || token->tag_id == LXB_TAG_BODY);
    }

    token = limits->callback(tkz, token, limits->ctx);

    if (token == NULL) {
      return NULL;
    }

    if (limits->max_open &&
        limits->parser->tree->open_elements->length > *limits->max_open) {
      limits->exceeded = Exceeded::depth;
      return NULL;
    }

    if (limits->max_memory &&
        limits->memory.bytes() - limits->initial_memory > *limits->max_memory) {
      limits->exceeded = Exceeded::memory;
      return NULL;
    }

    if (merges_attributes) {
      auto open_elements = limits->parser->tree->open_elements;

      // <html> and <body> are the first two open elements.
      for (size_t i = 0; i < open_elements->length && i < 2; i++) {
        auto element = lxb_dom_interface_element(open_elements->list[i]);

        if (more_than(element->first_attr, *limits->max_attributes)) {
          limits->exceeded = Exceeded::merged_attributes;
          return NULL;
        }
      }
    }

    return token;
  }

  lxb_html_parser_t *parser;
  lxb_html_tokenizer_token_f callback;
  void *ctx;
  std::optional<uint64_t> max_open;
  std::optional<uint64_t> max_memory;
  std::optional<uint64_t> max_attributes;
  DocumentMemory memory;
  uint64_t initial_memory;
  std::optional<std::chrono::steady_clock::time_point> deadline;
  uint64_t tokens = 0;
};

void throw_limit_exceeded(ParseLimits::Exceeded exceeded,
                          std::optional<uint64_t> max_depth,
                          std::optional<uint64_t> max_memory,
                          std::optional<uint64_t> max_attributes,
                          std::optional<uint64_t> timeout) {
  switch (exceeded) {
  case ParseLimits::Exceeded::none:
    return;

  case ParseLimits::Exceeded::depth:
    throw std::runtime_error("failed to parse html, elements nest deeper than "
                             ":max_depth (" +
                             std::to_string(*max_depth) + ")");

  case ParseLimits::Exceeded::memory:
    throw std::runtime_error("failed to parse html, the document takes more "
                             "memory than :max_memory (" +
                             std::to_string(*max_memory) + " bytes)");

  case ParseLimits::Exceeded::attributes:
    throw std::runtime_error("failed to parse html, a tag has more attributes "
                             "than :max_attributes (" +
                             std::to_string(*max_attributes) + ")");

  case ParseLimits::Exceeded::merged_attributes:
    throw std::runtime_error(
        "failed to parse html, repeated <html> or <body> tags give an element "
        "more attributes than :max_attributes (" +
        std::to_string(*max_attributes) + ")");

  case ParseLimits::Exceeded::timeout:
    throw std::runtime_error("failed to parse html, parsing took longer than "
                             ":timeout (" +
                             std::to_string(*timeout) + " ms)");
  }
}

lxb_html_document_t *create_document() {
  auto document = lxb_html_document_create();
  if (document == NULL) {
    throw std::runtime_error("failed to create document");
  }

  // Skip DOM updates such as copying option content into <selectedcontent>.
  lxb_html_document_dom_opt_set(document, LXB_DOM_DOCUMENT_OPT_WO_EVENTS);
  return document;
}

ExLazyHTML from_document(ErlNifEnv *env, ErlNifBinary html,
                         std::optional<uint64_t> max_depth,
                         std::optional<uint64_t> max_memory,
                         std::optional<uint64_t> max_attributes,
                         std::optional<uint64_t> timeout) {
  auto document = create_document();
  auto document_guard =
      ScopeGuard([&]() { lxb_html_document_destroy(document); });

  auto status = lxb_html_document_parse_chunk_begin(document);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to parse html document");
  }

  auto limits = std::optional<ParseLimits>();
  if (max_depth || max_memory || max_attributes || timeout) {
    // <html> is at depth 1.
    limits.emplace(document, max_depth, max_memory, max_attributes, timeout);
  }

  status = lxb_html_document_parse_chunk(document, html.data, html.size);
  if (status == LXB_STATUS_OK) {
    status = lxb_html_document_parse_chunk_end(document);
  }

  if (limits) {
    throw_limit_exceeded(limits->exceeded, max_depth, max_memory,
                         max_attributes, timeout);
  }

  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to parse html document");
  }

  limits.reset();

  auto document_ref = std::make_shared<DocumentRef>(document, false);
  document_guard.deactivate();

  auto nodes = std::vector<lxb_dom_node_t *>();
  for (auto node = lxb_dom_node_first_child(lxb_dom_interface_node(document));
       node != NULL; node = lxb_dom_node_next(node)) {
    nodes.push_back(node);
  }

  return ExLazyHTML(fine::make_resource<LazyHTML>(document_ref, nodes, false));
}

FINE_NIF(from_document, ERL_NIF_DIRTY_JOB_CPU_BOUND);

ExLazyHTML from_fragment(ErlNifEnv *env, ErlNifBinary html,
                         std::optional<uint64_t> max_depth,
                         std::optional<uint64_t> max_memory,
                         std::optional<uint64_t> max_attributes,
                         std::optional<uint64_t> timeout) {
  auto document = create_document();
  auto document_guard =
      ScopeGuard([&]() { lxb_html_document_destroy(document); });

  auto context = lxb_dom_document_create_element(
      &document->dom_document, reinterpret_cast<const lxb_char_t *>("body"), 4,
      NULL);

  auto status = lxb_html_document_parse_fragment_chunk_begin(document, context);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to parse html fragment");
  }

  auto limits = std::optional<ParseLimits>();
  if (max_depth || max_memory || max_attributes || timeout) {
    // The stack of open elements always has the fragment's <html> root and we
    // do not count it towards the limit.
    auto max_open = std::optional<uint64_t>();
    if (max_depth) {
      max_open = *max_depth + 1;
    }
    limits.emplace(document, max_open, max_memory, max_attributes, timeout);
  }

  lxb_dom_node_t *parse_root = NULL;

  status =
      lxb_html_document_parse_fragment_chunk(document, html.data, html.size);
  if (status == LXB_STATUS_OK) {
    parse_root = lxb_html_document_parse_fragment_chunk_end(document);
  }

  if (limits) {
    throw_limit_exceeded(limits->exceeded, max_depth, max_memory,
                         max_attributes, timeout);
  }

  if (parse_root == NULL) {
    throw std::runtime_error("failed to parse html fragment");
  }

  limits.reset();

  auto document_ref = std::make_shared<DocumentRef>(document, true);
  document_guard.deactivate();

  auto nodes = std::vector<lxb_dom_node_t *>();
  for (auto node = lxb_dom_node_first_child(parse_root); node != NULL;
       node = lxb_dom_node_next(node)) {
    nodes.push_back(node);
  }

  return ExLazyHTML(fine::make_resource<LazyHTML>(document_ref, nodes, false));
}

FINE_NIF(from_fragment, ERL_NIF_DIRTY_JOB_CPU_BOUND);

void append_escaping(std::string &html, const unsigned char *data,
                     size_t length, size_t unescaped_prefix_size = 0) {
  size_t offset = 0;
  size_t size = unescaped_prefix_size;

  for (size_t i = unescaped_prefix_size; i < length; ++i) {
    auto ch = data[i];
    if (ch == '<') {
      if (size > 0) {
        html.append(reinterpret_cast<const char *>(data + offset), size);
      }
      offset = i + 1;
      size = 0;
      html.append("&lt;");
    } else if (ch == '>') {
      if (size > 0) {
        html.append(reinterpret_cast<const char *>(data + offset), size);
      }
      offset = i + 1;
      size = 0;
      html.append("&gt;");
    } else if (ch == '&') {
      if (size > 0) {
        html.append(reinterpret_cast<const char *>(data + offset), size);
      }
      offset = i + 1;
      size = 0;
      html.append("&amp;");
    } else if (ch == '"') {
      if (size > 0) {
        html.append(reinterpret_cast<const char *>(data + offset), size);
      }
      offset = i + 1;
      size = 0;
      html.append("&quot;");
    } else if (ch == '\'') {
      if (size > 0) {
        html.append(reinterpret_cast<const char *>(data + offset), size);
      }
      offset = i + 1;
      size = 0;
      html.append("&#39;");
    } else {
      size++;
    }
  }

  if (size > 0) {
    html.append(reinterpret_cast<const char *>(data + offset), size);
  }
}

bool is_noescape_text_node(lxb_dom_node_t *node) {
  // Only HTML elements have raw text content.
  if (node->parent != NULL && node->parent->ns == LXB_NS_HTML) {
    switch (node->parent->local_name) {
    case LXB_TAG_STYLE:
    case LXB_TAG_SCRIPT:
    case LXB_TAG_XMP:
    case LXB_TAG_IFRAME:
    case LXB_TAG_NOEMBED:
    case LXB_TAG_NOFRAMES:
    case LXB_TAG_PLAINTEXT:
      return true;
    }
  }

  return false;
}

size_t leading_whitespace_size(const unsigned char *data, size_t length) {
  auto size = 0;

  for (size_t i = 0; i < length; i++) {
    auto ch = data[i];

    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
      size++;
    } else {
      return size;
    }
  }

  return size;
}

lxb_dom_node_t *template_aware_first_child(lxb_dom_node_t *node) {
  if (lxb_html_tree_node_is(node, LXB_TAG_TEMPLATE)) {
    // <template> elements don't have direct children, instead they hold
    // a document fragment node, so we reach for its first child instead.
    return lxb_html_interface_template(node)->content->node.first_child;
  } else {
    return lxb_dom_node_first_child(node);
  }
}

void append_node_html(lxb_dom_node_t *node, bool skip_whitespace_nodes,
                      std::string &html) {
  // We use an explicit stack instead of recursion to avoid stack
  // overflow on deeply nested trees.
  struct StackFrame {
    lxb_dom_node_t *next_child;
    std::string closing_tag;
  };

  std::vector<StackFrame> stack;

  auto current = node;

  while (true) {
    if (current->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto character_data = lxb_dom_interface_character_data(current);

      auto whitespace_size = leading_whitespace_size(
          character_data->data.data, character_data->data.length);

      if (whitespace_size == character_data->data.length &&
          skip_whitespace_nodes) {
        // Append nothing
      } else {
        if (is_noescape_text_node(current)) {
          html.append(reinterpret_cast<char *>(character_data->data.data),
                      character_data->data.length);
        } else {
          append_escaping(html, character_data->data.data,
                          character_data->data.length, whitespace_size);
        }
      }
    } else if (current->type == LXB_DOM_NODE_TYPE_COMMENT) {
      auto character_data = lxb_dom_interface_character_data(current);
      html.append("<!--");
      html.append(reinterpret_cast<char *>(character_data->data.data),
                  character_data->data.length);
      html.append("-->");
    } else if (current->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      auto element = lxb_dom_interface_element(current);
      size_t name_length;
      auto name = lxb_dom_element_qualified_name(element, &name_length);
      if (name == NULL) {
        throw std::runtime_error("failed to read tag name");
      }
      html.append("<");
      html.append(reinterpret_cast<const char *>(name), name_length);

      for (auto attribute = lxb_dom_element_first_attribute(element);
           attribute != NULL;
           attribute = lxb_dom_element_next_attribute(attribute)) {
        html.append(" ");

        size_t name_length;
        auto name = lxb_dom_attr_qualified_name(attribute, &name_length);
        html.append(reinterpret_cast<const char *>(name), name_length);

        html.append("=\"");

        size_t value_length;
        auto value = lxb_dom_attr_value(attribute, &value_length);
        append_escaping(html, value, value_length);

        html.append("\"");
      }

      if (lxb_html_node_is_void(current)) {
        html.append("/>");
      } else {
        html.append(">");

        auto closing = std::string("</");
        closing.append(reinterpret_cast<const char *>(name), name_length);
        closing.append(">");

        auto first_child = template_aware_first_child(current);

        if (first_child == nullptr) {
          html.append(closing);
        } else {
          stack.push_back({lxb_dom_node_next(first_child), std::move(closing)});
          // Immediately process the child.
          current = first_child;
          continue;
        }
      }
    }

    // Advance to the next sibling, or pop frames until we find one.
    while (!stack.empty()) {
      auto &frame = stack.back();

      if (frame.next_child != nullptr) {
        current = frame.next_child;
        frame.next_child = lxb_dom_node_next(current);
        break;
      }

      html.append(frame.closing_tag);
      stack.pop_back();
    }

    if (stack.empty()) {
      return;
    }
  }
}

std::string to_html(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                    bool skip_whitespace_nodes) {
  auto string = std::string();

  for (auto node : ex_lazy_html.resource->nodes) {
    append_node_html(node, skip_whitespace_nodes, string);
  }

  return string;
}

FINE_NIF(to_html, 0);

ERL_NIF_TERM attributes_to_term(ErlNifEnv *env, lxb_dom_element_t *element,
                                bool sort_attributes) {
  auto attributes = std::vector<std::tuple<std::string, std::string>>();

  for (auto attribute = lxb_dom_element_first_attribute(element);
       attribute != NULL;
       attribute = lxb_dom_element_next_attribute(attribute)) {
    size_t name_length;
    auto name = lxb_dom_attr_qualified_name(attribute, &name_length);

    size_t value_length;
    auto value = lxb_dom_attr_value(attribute, &value_length);

    auto name_string =
        std::string(reinterpret_cast<const char *>(name), name_length);
    auto value_string =
        std::string(reinterpret_cast<const char *>(value), value_length);

    attributes.push_back(std::make_tuple(name_string, value_string));
  }

  if (sort_attributes) {
    std::sort(attributes.begin(), attributes.end(),
              [](const auto &left, const auto &right) {
                return std::get<0>(left) < std::get<0>(right);
              });
  }

  return fine::encode(env, attributes);
}

void node_to_tree(ErlNifEnv *env, lxb_dom_node_t *node,
                  std::vector<ERL_NIF_TERM> &tree, bool sort_attributes,
                  bool skip_whitespace_nodes) {
  // We use an explicit stack instead of recursion to avoid stack
  // overflow on deeply nested trees.
  struct StackFrame {
    lxb_dom_node_t *next_child;
    ERL_NIF_TERM name_term;
    ERL_NIF_TERM attrs_term;
    std::vector<ERL_NIF_TERM> children;
  };

  std::vector<StackFrame> stack;

  auto current = node;

  while (true) {
    if (current->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto character_data = lxb_dom_interface_character_data(current);

      auto whitespace_size = leading_whitespace_size(
          character_data->data.data, character_data->data.length);

      if (!(whitespace_size == character_data->data.length &&
            skip_whitespace_nodes)) {
        auto term = make_new_binary(env, character_data->data.length,
                                    character_data->data.data);
        auto &target = stack.empty() ? tree : stack.back().children;
        target.push_back(term);
      }
    } else if (current->type == LXB_DOM_NODE_TYPE_COMMENT) {
      auto character_data = lxb_dom_interface_character_data(current);
      auto term = make_new_binary(env, character_data->data.length,
                                  character_data->data.data);
      auto &target = stack.empty() ? tree : stack.back().children;
      target.push_back(
          enif_make_tuple2(env, fine::encode(env, atoms::comment), term));
    } else if (current->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      auto element = lxb_dom_interface_element(current);

      size_t name_length;
      auto name = lxb_dom_element_qualified_name(element, &name_length);
      if (name == NULL) {
        throw std::runtime_error("failed to read tag name");
      }
      auto name_term = make_new_binary(env, name_length, name);
      auto attrs_term = attributes_to_term(env, element, sort_attributes);

      auto first_child = template_aware_first_child(current);

      if (first_child == nullptr) {
        auto children_term = enif_make_list(env, 0);
        auto &target = stack.empty() ? tree : stack.back().children;
        target.push_back(
            enif_make_tuple3(env, name_term, attrs_term, children_term));
      } else {
        stack.push_back(
            {lxb_dom_node_next(first_child), name_term, attrs_term, {}});
        // Immediately process the child.
        current = first_child;
        continue;
      }
    }

    // Advance to the next sibling, or pop frames until we find one.
    while (!stack.empty()) {
      auto &frame = stack.back();

      if (frame.next_child != nullptr) {
        current = frame.next_child;
        frame.next_child = lxb_dom_node_next(current);
        break;
      }

      auto children_term = enif_make_list_from_array(
          env, frame.children.data(),
          static_cast<unsigned int>(frame.children.size()));
      auto element_term = enif_make_tuple3(env, frame.name_term,
                                           frame.attrs_term, children_term);

      stack.pop_back();

      auto &target = stack.empty() ? tree : stack.back().children;
      target.push_back(element_term);
    }

    if (stack.empty()) {
      return;
    }
  }
}

fine::Term to_tree(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                   bool sort_attributes, bool skip_whitespace_nodes) {
  auto tree = std::vector<ERL_NIF_TERM>();

  for (auto node : ex_lazy_html.resource->nodes) {
    node_to_tree(env, node, tree, sort_attributes, skip_whitespace_nodes);
  }

  return enif_make_list_from_array(env, tree.data(),
                                   static_cast<unsigned int>(tree.size()));
}

FINE_NIF(to_tree, 0);

std::optional<uintptr_t> get_tag_namespace(ErlNifBinary name) {
  if (strncmp("svg", reinterpret_cast<char *>(name.data), name.size) == 0) {
    // For SVG we explicitly set the namespace, similar to
    // `document.createElementNS`. It is important because attribute
    // names are lowercased for HTML elements, but should not be
    // lowercased inside SVG.
    return LXB_NS_SVG;
  }

  return std::nullopt;
}

void insert_children_from_tree(ErlNifEnv *env, lxb_html_document_t *document,
                               lxb_dom_node_t *root,
                               std::vector<fine::Term> tree,
                               std::optional<uintptr_t> ns) {
  using ExText = ErlNifBinary;
  using ExElement =
      std::tuple<ErlNifBinary,
                 std::vector<std::tuple<ErlNifBinary, ErlNifBinary>>,
                 std::vector<fine::Term>>;
  using ExComment = std::tuple<fine::Atom, ErlNifBinary>;

  // We use an explicit stack instead of recursion to avoid stack
  // overflow on deeply nested trees.
  struct StackFrame {
    lxb_dom_node_t *parent;
    std::vector<fine::Term> children;
    size_t index;
    std::optional<uintptr_t> ns;
  };

  std::vector<StackFrame> stack;

  stack.push_back({root, tree, 0, ns});

  while (!stack.empty()) {
    auto &frame = stack.back();

    if (frame.index >= frame.children.size()) {
      stack.pop_back();
      continue;
    }

    auto current_item = frame.children[frame.index];
    auto current_ns = frame.ns;
    auto current_parent = frame.parent;
    frame.index++;

    auto decoded = fine::decode<std::variant<ExText, ExElement, ExComment>>(
        env, current_item);

    lxb_dom_node_t *node = nullptr;

    if (auto text_ptr = std::get_if<ExText>(&decoded)) {
      auto text = lxb_dom_document_create_text_node(
          &document->dom_document, text_ptr->data, text_ptr->size);
      if (text == NULL) {
        throw std::runtime_error("failed to create text node");
      }
      node = lxb_dom_interface_node(text);
    } else if (auto element_ptr = std::get_if<ExElement>(&decoded)) {
      auto &[name, attributes, children_tree] = *element_ptr;

      auto element = lxb_dom_document_create_element(
          &document->dom_document, name.data, name.size, NULL);

      node = lxb_dom_interface_node(element);

      if (!current_ns) {
        current_ns = get_tag_namespace(name);
      }

      if (current_ns) {
        node->ns = current_ns.value();
      }

      for (auto &[key, value] : attributes) {
        auto attr = lxb_dom_element_set_attribute(element, key.data, key.size,
                                                  value.data, value.size);
        if (attr == NULL) {
          throw std::runtime_error("failed to set element attribute");
        }
      }

      auto insert_parent = node;

      if (lxb_html_tree_node_is(node, LXB_TAG_TEMPLATE)) {
        // <template> elements don't have direct children, instead they hold
        // a document fragment node, so we insert into the fragment instead.
        insert_parent = &lxb_html_interface_template(node)->content->node;
      }

      if (!children_tree.empty()) {
        // Note: push_back may invalidate frame reference, if reallocation
        // occurs, so we do it last.
        stack.push_back(
            {insert_parent, std::move(children_tree), 0, current_ns});
      }
    } else {
      auto &[atom, content] = std::get<ExComment>(decoded);

      if (!(atom == atoms::comment)) {
        throw std::invalid_argument("tuple contains unexpected atom: :" +
                                    atom.to_string());
      }

      auto comment = lxb_dom_document_create_comment(
          &document->dom_document, content.data, content.size);
      if (comment == NULL) {
        throw std::runtime_error("failed to create comment node");
      }
      node = lxb_dom_interface_node(comment);
    }

    lxb_dom_node_insert_child(current_parent, node);
  }
}

ExLazyHTML from_tree(ErlNifEnv *env, std::vector<fine::Term> tree) {
  auto document = create_document();
  auto document_guard =
      ScopeGuard([&]() { lxb_html_document_destroy(document); });

  auto root = lxb_dom_interface_node(document);
  auto nodes = std::vector<lxb_dom_node_t *>();

  insert_children_from_tree(env, document, root, tree, std::nullopt);

  for (auto child = lxb_dom_node_first_child(root); child != NULL;
       child = lxb_dom_node_next(child)) {
    nodes.push_back(child);
  }

  bool is_fragment =
      nodes.empty() || !lxb_html_tree_node_is(nodes.front(), LXB_TAG_HTML);

  auto document_ref = std::make_shared<DocumentRef>(document, is_fragment);
  document_guard.deactivate();

  return ExLazyHTML(fine::make_resource<LazyHTML>(document_ref, nodes, false));
}

FINE_NIF(from_tree, 0);

lxb_css_selector_list_t *parse_css_selector(lxb_css_parser_t *parser,
                                            ErlNifBinary css_selector) {
  auto css_selector_list =
      lxb_css_selectors_parse(parser, css_selector.data, css_selector.size);
  // When Lexbor discards an invalid selector inside :has(), :is(), or :where(),
  // it resets the status to OK. If no selectors remain, it returns a null list.
  if (parser->status == LXB_STATUS_ERROR_UNEXPECTED_DATA ||
      (parser->status == LXB_STATUS_OK && css_selector_list == nullptr)) {
    throw std::invalid_argument(
        "got invalid css selector: " +
        std::string(reinterpret_cast<char *>(css_selector.data),
                    css_selector.size));
  }
  if (parser->status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to parse css selector");
  }

  return css_selector_list;
}

ExLazyHTML query(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                 ErlNifBinary css_selector) {
  auto parser = lxb_css_parser_create();
  auto status = lxb_css_parser_init(parser, NULL);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to create css parser");
  }
  auto parser_guard =
      ScopeGuard([&]() { lxb_css_parser_destroy(parser, true); });

  auto css_selector_list = parse_css_selector(parser, css_selector);
  auto css_selector_list_guard = ScopeGuard(
      [&]() { lxb_css_selector_list_destroy_memory(css_selector_list); });

  auto selectors = lxb_selectors_create();
  status = lxb_selectors_init(selectors);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to create selectors");
  }
  auto selectors_guard =
      ScopeGuard([&]() { lxb_selectors_destroy(selectors, true); });

  // By default the find callback can be called multiple times with
  // the same element, if it matches multiple selectors in the list.
  // This options changes the behaviour, so that we get unique elements.
  lxb_selectors_opt_set(selectors, static_cast<lxb_selectors_opt_t>(
                                       LXB_SELECTORS_OPT_MATCH_FIRST |
                                       LXB_SELECTORS_OPT_MATCH_ROOT));

  auto nodes = std::vector<lxb_dom_node_t *>();
  auto inserted_nodes = std::unordered_set<lxb_dom_node_t *>();

  struct FindCtx {
    std::vector<lxb_dom_node_t *> *nodes;
    std::unordered_set<lxb_dom_node_t *> *inserted_nodes;
  };

  auto ctx = FindCtx{&nodes, &inserted_nodes};

  for (auto node : ex_lazy_html.resource->nodes) {
    status = lxb_selectors_find(
        selectors, node, css_selector_list,
        [](lxb_dom_node_t *node, lxb_css_selector_specificity_t spec,
           void *ctx) -> lxb_status_t {
          auto find_ctx = static_cast<FindCtx *>(ctx);
          if (find_ctx->inserted_nodes->insert(node).second) {
            find_ctx->nodes->push_back(node);
          }
          return LXB_STATUS_OK;
        },
        &ctx);
    if (status != LXB_STATUS_OK) {
      throw std::runtime_error("failed to run find");
    }
  }

  return ExLazyHTML(fine::make_resource<LazyHTML>(
      ex_lazy_html.resource->document_ref, nodes, true));
}

FINE_NIF(query, ERL_NIF_DIRTY_JOB_CPU_BOUND);

ExLazyHTML filter(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                  ErlNifBinary css_selector) {
  auto parser = lxb_css_parser_create();
  auto status = lxb_css_parser_init(parser, NULL);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to create css parser");
  }
  auto parser_guard =
      ScopeGuard([&]() { lxb_css_parser_destroy(parser, true); });

  auto css_selector_list = parse_css_selector(parser, css_selector);
  auto css_selector_list_guard = ScopeGuard(
      [&]() { lxb_css_selector_list_destroy_memory(css_selector_list); });

  auto selectors = lxb_selectors_create();
  status = lxb_selectors_init(selectors);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to create selectors");
  }
  auto selectors_guard =
      ScopeGuard([&]() { lxb_selectors_destroy(selectors, true); });

  // By default the find callback can be called multiple times with
  // the same element, if it matches multiple selectors in the list.
  // This options changes the behaviour, so that we get unique elements.
  lxb_selectors_opt_set(selectors, LXB_SELECTORS_OPT_MATCH_FIRST);

  auto nodes = std::vector<lxb_dom_node_t *>();

  for (auto node : ex_lazy_html.resource->nodes) {
    status = lxb_selectors_match_node(
        selectors, node, css_selector_list,
        [](lxb_dom_node_t *node, lxb_css_selector_specificity_t spec,
           void *ctx) -> lxb_status_t {
          auto nodes_ptr = static_cast<std::vector<lxb_dom_node_t *> *>(ctx);
          nodes_ptr->push_back(node);
          return LXB_STATUS_OK;
        },
        &nodes);
    if (status != LXB_STATUS_OK) {
      throw std::runtime_error("failed to run match");
    }
  }

  return ExLazyHTML(fine::make_resource<LazyHTML>(
      ex_lazy_html.resource->document_ref, nodes, true));
}

FINE_NIF(filter, 0);

bool matches_id(lxb_dom_node_t *node, ErlNifBinary *id) {
  if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
    auto element = lxb_dom_interface_element(node);

    size_t value_length;
    auto value = lxb_dom_element_get_attribute(
        element, reinterpret_cast<const lxb_char_t *>("id"), 2, &value_length);

    if (value != NULL && value_length == id->size &&
        lexbor_str_data_ncmp(value, id->data, id->size)) {
      return true;
    }
  }

  return false;
}

ExLazyHTML query_by_id(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                       ErlNifBinary id) {
  auto nodes = std::vector<lxb_dom_node_t *>();
  auto seen = std::unordered_set<lxb_dom_node_t *>();

  struct WalkCtx {
    std::vector<lxb_dom_node_t *> *nodes;
    std::unordered_set<lxb_dom_node_t *> *seen;
    ErlNifBinary *id;
  };

  auto ctx = WalkCtx{&nodes, &seen, &id};

  for (auto node : ex_lazy_html.resource->nodes) {
    if (matches_id(node, &id)) {
      if (seen.insert(node).second) {
        nodes.push_back(node);
      }
    }

    lxb_dom_node_simple_walk(
        node,
        [](lxb_dom_node_t *node, void *ctx) -> lexbor_action_t {
          auto walk_ctx = static_cast<WalkCtx *>(ctx);
          if (matches_id(node, walk_ctx->id)) {
            if (walk_ctx->seen->insert(node).second) {
              walk_ctx->nodes->push_back(node);
            }
          }

          return LEXBOR_ACTION_OK;
        },
        &ctx);
  }

  return ExLazyHTML(fine::make_resource<LazyHTML>(
      ex_lazy_html.resource->document_ref, nodes, true));
}

FINE_NIF(query_by_id, 0);

ExLazyHTML child_nodes(ErlNifEnv *env, ExLazyHTML ex_lazy_html) {
  auto nodes = std::vector<lxb_dom_node_t *>();

  for (auto node : ex_lazy_html.resource->nodes) {
    for (auto child = lxb_dom_node_first_child(node); child != NULL;
         child = lxb_dom_node_next(child)) {
      nodes.push_back(child);
    }
  }

  return ExLazyHTML(fine::make_resource<LazyHTML>(
      ex_lazy_html.resource->document_ref, nodes, true));
}

FINE_NIF(child_nodes, 0);

ExLazyHTML parent_node(ErlNifEnv *env, ExLazyHTML ex_lazy_html) {
  bool is_fragment = ex_lazy_html.resource->document_ref->is_fragment;
  auto nodes = std::vector<lxb_dom_node_t *>();
  auto inserted_nodes = std::unordered_set<lxb_dom_node_t *>();

  for (auto node : ex_lazy_html.resource->nodes) {
    auto parent = lxb_dom_node_parent(node);
    if (parent != NULL && parent->type == LXB_DOM_NODE_TYPE_ELEMENT &&
        !(is_fragment && lxb_html_tree_node_is(parent, LXB_TAG_HTML))) {
      if (inserted_nodes.insert(parent).second) {
        nodes.push_back(parent);
      }
    }
  }
  return ExLazyHTML(fine::make_resource<LazyHTML>(
      ex_lazy_html.resource->document_ref, nodes, true));
}
FINE_NIF(parent_node, ERL_NIF_DIRTY_JOB_CPU_BOUND);

std::vector<int64_t> nth_child(ErlNifEnv *env, ExLazyHTML ex_lazy_html) {
  auto values = std::vector<int64_t>();
  for (auto node : ex_lazy_html.resource->nodes) {
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
      continue;
    }

    auto parent = lxb_dom_node_parent(node);
    if (parent == NULL) {
      // We're at the root, nth_child is 1
      values.push_back(1);
    } else {
      int64_t i = 1;
      for (auto child = lxb_dom_node_first_child(parent); child != NULL;
           child = lxb_dom_node_next(child)) {
        if (child == node) {
          break;
        }
        if (child->type == LXB_DOM_NODE_TYPE_ELEMENT) {
          i++;
        }
      }
      values.push_back(i);
    }
  }

  return values;
}
FINE_NIF(nth_child, ERL_NIF_DIRTY_JOB_CPU_BOUND);

bool is_ascii_digit(lxb_codepoint_t codepoint) {
  return codepoint >= '0' && codepoint <= '9';
}

bool is_ascii_letter(lxb_codepoint_t codepoint) {
  return (codepoint >= 'a' && codepoint <= 'z') ||
         (codepoint >= 'A' && codepoint <= 'Z');
}

void append_css_codepoint_escape(std::string &identifier,
                                 lxb_codepoint_t codepoint) {
  char buffer[6];
  auto result = std::to_chars(buffer, buffer + sizeof(buffer), codepoint, 16);
  if (result.ec != std::errc()) {
    throw std::runtime_error("failed to escape tag name");
  }

  identifier.push_back('\\');
  identifier.append(buffer, result.ptr);
  identifier.push_back(' ');
}

void append_css_identifier(std::string &identifier, const lxb_char_t *data,
                           size_t length) {
  auto current = data;
  auto end = data + length;
  size_t index = 0;

  while (current < end) {
    auto codepoint = lxb_encoding_decode_valid_utf_8_single(&current, end);
    if (codepoint == LXB_ENCODING_DECODE_ERROR) {
      throw std::runtime_error("tag name is not valid UTF-8");
    }

    bool leading_digit = index == 0 && is_ascii_digit(codepoint);
    bool digit_after_leading_hyphen =
        index == 1 && data[0] == '-' && is_ascii_digit(codepoint);
    bool control = codepoint <= 0x1F || codepoint == 0x7F;

    // Lexbor's selector parser currently requires some non-ASCII identifier
    // code points to be escaped, even though CSS allows them unescaped
    // (see lxb_css_syntax_state_non_ascii). Instead of special casing those
    // ranges, we simply escape all non-ASCII code points.
    if (leading_digit || digit_after_leading_hyphen || control ||
        codepoint >= 0x80) {
      append_css_codepoint_escape(identifier, codepoint);
    } else if (is_ascii_letter(codepoint) || is_ascii_digit(codepoint) ||
               codepoint == '-' || codepoint == '_') {
      if (index == 0 && codepoint == '-' && length == 1) {
        identifier.append("\\-");
      } else {
        identifier.push_back(static_cast<char>(codepoint));
      }
    } else {
      identifier.push_back('\\');
      identifier.push_back(static_cast<char>(codepoint));
    }

    index++;
  }
}

std::vector<std::string> css_path(ErlNifEnv *env, ExLazyHTML ex_lazy_html) {
  auto paths = std::vector<std::string>();
  bool is_fragment = ex_lazy_html.resource->document_ref->is_fragment;

  for (auto node : ex_lazy_html.resource->nodes) {
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
      continue;
    }

    auto segments = std::vector<std::string>();
    auto current = node;

    while (current != NULL && current->type == LXB_DOM_NODE_TYPE_ELEMENT &&
           !(is_fragment && lxb_html_tree_node_is(current, LXB_TAG_HTML))) {
      auto element = lxb_dom_interface_element(current);

      size_t name_length;
      auto name = lxb_dom_element_qualified_name(element, &name_length);
      if (name == NULL) {
        throw std::runtime_error("failed to read tag name");
      }

      int64_t position = 1;
      // Scanning backwards avoids building a child-index table, but makes a
      // batch selecting many siblings O(n^2) in the worst case.
      for (auto sibling = lxb_dom_node_prev(current); sibling != NULL;
           sibling = lxb_dom_node_prev(sibling)) {
        if (sibling->type == LXB_DOM_NODE_TYPE_ELEMENT) {
          position++;
        }
      }

      auto segment = std::string();
      append_css_identifier(segment, name, name_length);
      segment.append(":nth-child(");
      segment.append(std::to_string(position));
      segment.push_back(')');
      segments.push_back(std::move(segment));

      current = lxb_dom_node_parent(current);
    }

    auto path = std::string();
    for (auto segment = segments.rbegin(); segment != segments.rend();
         ++segment) {
      if (!path.empty()) {
        path.append(" > ");
      }
      path.append(*segment);
    }
    paths.push_back(std::move(path));
  }

  return paths;
}
FINE_NIF(css_path, ERL_NIF_DIRTY_JOB_CPU_BOUND);

void node_text(lxb_dom_node_t *node, std::string &content,
               std::optional<std::string> &separator) {
  // We use an explicit stack instead of recursion to avoid stack
  // overflow on deeply nested trees.
  struct StackFrame {
    lxb_dom_node_t *next_child;
  };

  std::vector<StackFrame> stack;

  auto current = node;

  while (true) {
    if (current->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto character_data = lxb_dom_interface_character_data(current);
      if (character_data->data.length > 0) {
        if (separator.has_value() && !content.empty()) {
          content.append(separator.value());
        }
        content.append(reinterpret_cast<char *>(character_data->data.data),
                       character_data->data.length);
      }
    } else if (current->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      auto first_child = template_aware_first_child(current);
      if (first_child != nullptr) {
        stack.push_back({lxb_dom_node_next(first_child)});
        current = first_child;
        continue;
      }
    }

    // Advance to the next sibling, or pop frames until we find one.
    while (!stack.empty()) {
      auto &frame = stack.back();

      if (frame.next_child != nullptr) {
        current = frame.next_child;
        frame.next_child = lxb_dom_node_next(current);
        break;
      }

      stack.pop_back();
    }

    if (stack.empty()) {
      return;
    }
  }
}

std::string text(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                 std::optional<std::string> separator) {
  auto content = std::string();

  for (auto node : ex_lazy_html.resource->nodes) {
    node_text(node, content, separator);
  }

  return content;
}

FINE_NIF(text, 0);

std::vector<fine::Term> attribute(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                                  ErlNifBinary name) {
  auto values = std::vector<fine::Term>();

  for (auto node : ex_lazy_html.resource->nodes) {
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      auto element = lxb_dom_interface_element(node);

      auto has_attribute =
          lxb_dom_element_has_attribute(element, name.data, name.size);

      if (has_attribute) {
        size_t value_length;
        auto value = lxb_dom_element_get_attribute(element, name.data,
                                                   name.size, &value_length);
        auto value_term = make_new_binary(env, value_length, value);
        values.push_back(value_term);
      }
    }
  }

  return values;
}

FINE_NIF(attribute, 0);

std::vector<fine::Term> attributes(ErlNifEnv *env, ExLazyHTML ex_lazy_html) {
  auto list = std::vector<fine::Term>();

  for (auto node : ex_lazy_html.resource->nodes) {
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      auto element = lxb_dom_interface_element(node);
      list.push_back(attributes_to_term(env, element, false));
    }
  }

  return list;
}

FINE_NIF(attributes, 0);

std::tuple<std::vector<ExLazyHTML>, bool> nodes(ErlNifEnv *env,
                                                ExLazyHTML ex_lazy_html) {
  auto list = std::vector<ExLazyHTML>();

  for (auto node : ex_lazy_html.resource->nodes) {
    list.push_back(ExLazyHTML(fine::make_resource<LazyHTML>(
        ex_lazy_html.resource->document_ref, std::vector({node}), true)));
  }

  return std::make_tuple(list, ex_lazy_html.resource->from_selector);
}

FINE_NIF(nodes, 0);

std::uint64_t num_nodes(ErlNifEnv *env, ExLazyHTML ex_lazy_html) {
  return ex_lazy_html.resource->nodes.size();
}

FINE_NIF(num_nodes, 0);

std::vector<fine::Term> tag(ErlNifEnv *env, ExLazyHTML ex_lazy_html) {
  auto values = std::vector<fine::Term>();

  for (auto node : ex_lazy_html.resource->nodes) {
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      auto element = lxb_dom_interface_element(node);

      size_t name_length;
      auto name = lxb_dom_element_qualified_name(element, &name_length);
      if (name == NULL) {
        throw std::runtime_error("failed to read tag name");
      }
      auto name_term = make_new_binary(env, name_length, name);
      values.push_back(name_term);
    }
  }

  return values;
}

FINE_NIF(tag, 0);

ExLazyHTML replace(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                   ErlNifBinary css_selector, ExLazyHTML ex_new_content) {
  // Parse the CSS selector
  auto parser = lxb_css_parser_create();
  auto status = lxb_css_parser_init(parser, NULL);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to create css parser");
  }
  auto parser_guard =
      ScopeGuard([&]() { lxb_css_parser_destroy(parser, true); });

  auto css_selector_list = parse_css_selector(parser, css_selector);

  // Find matching nodes
  auto matching_nodes = std::vector<lxb_dom_node_t *>();
  
  for (auto node : ex_lazy_html.resource->nodes) {
    auto selectors = lxb_selectors_create();
    auto status = lxb_selectors_init(selectors);
    if (status != LXB_STATUS_OK) {
      throw std::runtime_error("failed to create selectors");
    }
    auto selectors_guard =
        ScopeGuard([&]() { lxb_selectors_destroy(selectors, true); });

    std::vector<lxb_dom_node_t *> nodes_from_this_root;
    status = lxb_selectors_find(
        selectors, node, css_selector_list,
        [](lxb_dom_node_t *node, lxb_css_selector_specificity_t spec,
           void *ctx) -> lxb_status_t {
          auto nodes =
              reinterpret_cast<std::vector<lxb_dom_node_t *> *>(ctx);
          nodes->push_back(node);
          return LXB_STATUS_OK;
        },
        &nodes_from_this_root);
    if (status != LXB_STATUS_OK) {
      throw std::runtime_error("failed to run find");
    }
    
    matching_nodes.insert(matching_nodes.end(), nodes_from_this_root.begin(),
                         nodes_from_this_root.end());
  }

  // Check that exactly one node matches
  if (matching_nodes.size() == 0) {
    throw std::invalid_argument("no elements found matching selector");
  }
  if (matching_nodes.size() > 1) {
    throw std::invalid_argument("expected exactly 1 element matching selector, but found " + 
                               std::to_string(matching_nodes.size()));
  }

  auto target_node = matching_nodes[0];
  auto parent_node = lxb_dom_node_parent(target_node);
  
  if (parent_node == NULL) {
    throw std::runtime_error("cannot replace root node");
  }

  // Insert all new content nodes before the target node
  for (auto new_node : ex_new_content.resource->nodes) {
    // Clone the node to avoid ownership issues
    auto cloned_node = lxb_dom_node_clone(new_node, true);
    if (cloned_node == NULL) {
      throw std::runtime_error("failed to clone new content node");
    }
    lxb_dom_node_insert_before(target_node, cloned_node);
  }

  // Remove the target node
  lxb_dom_node_remove(target_node);

  // Return the original lazy_html (which has been modified in place)
  return ex_lazy_html;
}

FINE_NIF(replace, ERL_NIF_DIRTY_JOB_CPU_BOUND);

ExLazyHTML append_child(ErlNifEnv *env, ExLazyHTML ex_lazy_html,
                        ErlNifBinary css_selector, ExLazyHTML ex_child_content) {
  // Parse the CSS selector
  auto parser = lxb_css_parser_create();
  auto status = lxb_css_parser_init(parser, NULL);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to create css parser");
  }
  auto parser_guard =
      ScopeGuard([&]() { lxb_css_parser_destroy(parser, true); });

  auto css_selector_list = parse_css_selector(parser, css_selector);

  // Find matching nodes
  auto selectors = lxb_selectors_create();
  status = lxb_selectors_init(selectors);
  if (status != LXB_STATUS_OK) {
    throw std::runtime_error("failed to create selectors");
  }
  auto selectors_guard =
      ScopeGuard([&]() { lxb_selectors_destroy(selectors, true); });

  // Set selector options to match root nodes and get unique elements
  lxb_selectors_opt_set(selectors, static_cast<lxb_selectors_opt_t>(
                                       LXB_SELECTORS_OPT_MATCH_FIRST |
                                       LXB_SELECTORS_OPT_MATCH_ROOT));

  auto matching_nodes = std::vector<lxb_dom_node_t *>();
  
  for (auto node : ex_lazy_html.resource->nodes) {
    status = lxb_selectors_find(
        selectors, node, css_selector_list,
        [](lxb_dom_node_t *node, lxb_css_selector_specificity_t spec,
           void *ctx) -> lxb_status_t {
          auto nodes =
              reinterpret_cast<std::vector<lxb_dom_node_t *> *>(ctx);
          nodes->push_back(node);
          return LXB_STATUS_OK;
        },
        &matching_nodes);
    if (status != LXB_STATUS_OK) {
      throw std::runtime_error("failed to run find");
    }
  }

  // Check that exactly one node matches
  if (matching_nodes.size() == 0) {
    throw std::invalid_argument("no elements found matching selector");
  }
  if (matching_nodes.size() > 1) {
    throw std::invalid_argument("expected exactly 1 element matching selector, but found " + 
                               std::to_string(matching_nodes.size()));
  }

  auto parent_node = matching_nodes[0];

  // Append all child content nodes to the parent node
  for (auto child_node : ex_child_content.resource->nodes) {
    // Clone the node to avoid ownership issues
    auto cloned_node = lxb_dom_node_clone(child_node, true);
    if (cloned_node == NULL) {
      throw std::runtime_error("failed to clone child content node");
    }
    lxb_dom_node_insert_child(parent_node, cloned_node);
  }

  // Return the original lazy_html (which has been modified in place)
  return ex_lazy_html;
}

FINE_NIF(append_child, ERL_NIF_DIRTY_JOB_CPU_BOUND);

} // namespace lazy_html

FINE_INIT("Elixir.LazyHTML.NIF");
