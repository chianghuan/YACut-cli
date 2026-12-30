// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/svg_style_inliner.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yacut::vector {
namespace {

bool is_ascii_space(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f';
}

char ascii_lower_ch(char ch) noexcept {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
}

std::string ascii_lower_str(std::string_view sv) {
  std::string out(sv.size(), '\0');
  for (std::size_t i = 0; i < sv.size(); ++i) {
    out[i] = ascii_lower_ch(sv[i]);
  }
  return out;
}

std::string_view trim_sv(std::string_view sv) noexcept {
  while (!sv.empty() && is_ascii_space(sv.front())) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && is_ascii_space(sv.back())) {
    sv.remove_suffix(1);
  }
  return sv;
}

std::size_t find_icase(std::string_view haystack, std::string_view needle,
                       std::size_t start = 0) noexcept {
  if (needle.empty() || haystack.size() < needle.size() || start > haystack.size() - needle.size()) {
    return std::string_view::npos;
  }
  for (std::size_t i = start; i + needle.size() <= haystack.size(); ++i) {
    bool match = true;
    for (std::size_t j = 0; j < needle.size(); ++j) {
      if (ascii_lower_ch(haystack[i + j]) != ascii_lower_ch(needle[j])) {
        match = false;
        break;
      }
    }
    if (match) {
      return i;
    }
  }
  return std::string_view::npos;
}

bool is_supported_presentation_attr(std::string_view prop_lower) noexcept {
  static constexpr std::string_view kAllowed[] = {
      "fill",
      "fill-opacity",
      "fill-rule",
      "stroke",
      "stroke-width",
      "stroke-linecap",
      "stroke-linejoin",
      "stroke-miterlimit",
      "stroke-dasharray",
      "stroke-dashoffset",
      "stroke-opacity",
      "opacity",
      "stop-color",
      "stop-opacity",
      "color",
      "display",
      "visibility",
      "clip-path",
      "clip-rule",
      "mask",
      "filter",
      "flood-color",
      "flood-opacity",
      "lighting-color",
      "paint-order",
      "vector-effect",
      "shape-rendering",
      "font-family",
      "font-size",
      "font-weight",
      "font-style",
      "text-anchor",
      "letter-spacing",
      "dominant-baseline",
      "transform",
  };
  for (const std::string_view allowed : kAllowed) {
    if (allowed == prop_lower) {
      return true;
    }
  }
  return false;
}

struct CompoundSelector {
  bool universal = false;
  std::string tag;  // lowercase local name
  std::string id;   // exact id
  std::vector<std::string> classes;
  bool child_combinator_to_next = false;  // '>' vs descendant ' '
};

struct CssSelector {
  std::vector<CompoundSelector> chain;  // ancestor ... target (chain.back() is target element)
  std::uint32_t id_count = 0;
  std::uint32_t class_count = 0;
  std::uint32_t tag_count = 0;
};

struct CssDeclaration {
  std::string property;  // lowercase
  std::string value;
  bool important = false;
};

struct CssRule {
  CssSelector selector;
  std::vector<CssDeclaration> declarations;
  std::uint32_t order = 0;
};

struct ElementContext {
  std::string tag_lower;
  std::string id;
  std::vector<std::string> classes;
};

std::string strip_css_comments_and_cdata(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  std::size_t i = 0;
  while (i < raw.size()) {
    if (i + 9 <= raw.size() && raw.substr(i, 9) == "<![CDATA[") {
      i += 9;
      continue;
    }
    if (i + 3 <= raw.size() && raw.substr(i, 3) == "]]>") {
      i += 3;
      continue;
    }
    if (i + 4 <= raw.size() && raw.substr(i, 4) == "<!--") {
      i += 4;
      continue;
    }
    if (i + 3 <= raw.size() && raw.substr(i, 3) == "-->") {
      i += 3;
      continue;
    }
    if (i + 2 <= raw.size() && raw[i] == '/' && raw[i + 1] == '*') {
      const std::size_t end_c = raw.find("*/", i + 2);
      if (end_c == std::string_view::npos) {
        break;
      }
      i = end_c + 2;
      continue;
    }
    out.push_back(raw[i]);
    ++i;
  }
  return out;
}

bool is_ident_char(char ch) noexcept {
  const auto uch = static_cast<unsigned char>(ch);
  return std::isalnum(uch) != 0 || ch == '-' || ch == '_' || uch >= 0x80U;
}

std::string_view strip_xml_prefix(std::string_view qname) noexcept {
  const std::size_t colon = qname.find(':');
  if (colon != std::string_view::npos) {
    qname.remove_prefix(colon + 1U);
  }
  return qname;
}

bool parse_single_compound(std::string_view token, CompoundSelector& out,
                           CssSelector& totals) {
  token = trim_sv(token);
  if (token.empty()) {
    return false;
  }
  // Reject pseudo-classes/elements (:hover, ::before, :not(...)) so they never match statically.
  if (token.find(':') != std::string_view::npos || token.find('[') != std::string_view::npos) {
    return false;
  }

  std::size_t pos = 0;
  if (token[pos] == '*') {
    out.universal = true;
    ++pos;
  } else if (token[pos] != '.' && token[pos] != '#') {
    const std::size_t start = pos;
    while (pos < token.size() && is_ident_char(token[pos])) {
      ++pos;
    }
    if (pos == start) {
      return false;
    }
    out.tag = ascii_lower_str(token.substr(start, pos - start));
    ++totals.tag_count;
  }

  while (pos < token.size()) {
    const char kind = token[pos];
    if (kind != '.' && kind != '#') {
      return false;
    }
    ++pos;
    const std::size_t start = pos;
    while (pos < token.size() && is_ident_char(token[pos])) {
      ++pos;
    }
    if (pos == start) {
      return false;
    }
    const std::string ident(token.substr(start, pos - start));
    if (kind == '#') {
      if (!out.id.empty() && out.id != ident) {
        return false;
      }
      out.id = ident;
      ++totals.id_count;
    } else {
      out.classes.push_back(ident);
      ++totals.class_count;
    }
  }

  return out.universal || !out.tag.empty() || !out.id.empty() || !out.classes.empty();
}

bool parse_css_selector(std::string_view sel_text, CssSelector& out) {
  sel_text = trim_sv(sel_text);
  if (sel_text.empty()) {
    return false;
  }
  // Unsupported sibling combinators '+' or '~'
  if (sel_text.find('+') != std::string_view::npos ||
      sel_text.find('~') != std::string_view::npos) {
    return false;
  }

  out = CssSelector{};
  std::size_t i = 0;
  bool pending_child = false;
  while (i < sel_text.size()) {
    while (i < sel_text.size() && is_ascii_space(sel_text[i])) {
      ++i;
    }
    if (i >= sel_text.size()) {
      break;
    }
    if (sel_text[i] == '>') {
      if (out.chain.empty() || pending_child) {
        return false;
      }
      out.chain.back().child_combinator_to_next = true;
      pending_child = true;
      ++i;
      continue;
    }
    const std::size_t start = i;
    while (i < sel_text.size() && !is_ascii_space(sel_text[i]) && sel_text[i] != '>') {
      ++i;
    }
    CompoundSelector comp;
    if (!parse_single_compound(sel_text.substr(start, i - start), comp, out)) {
      return false;
    }
    out.chain.push_back(std::move(comp));
    pending_child = false;
  }
  return !out.chain.empty() && !pending_child;
}

std::vector<CssDeclaration> parse_declarations(std::string_view block) {
  std::vector<CssDeclaration> decls;
  std::size_t i = 0;
  while (i < block.size()) {
    // Split on ';' respecting quotes and parentheses (e.g. url("data:image/svg+xml;...")).
    const std::size_t start = i;
    char quote = '\0';
    int paren_depth = 0;
    while (i < block.size()) {
      const char ch = block[i];
      if (quote != '\0') {
        if (ch == quote) {
          quote = '\0';
        }
      } else if (ch == '"' || ch == '\'') {
        quote = ch;
      } else if (ch == '(') {
        ++paren_depth;
      } else if (ch == ')' && paren_depth > 0) {
        --paren_depth;
      } else if (ch == ';' && paren_depth == 0) {
        break;
      }
      ++i;
    }
    const std::string_view item = trim_sv(block.substr(start, i - start));
    if (i < block.size() && block[i] == ';') {
      ++i;
    }
    if (item.empty()) {
      continue;
    }
    const std::size_t colon = item.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    const std::string prop = ascii_lower_str(trim_sv(item.substr(0, colon)));
    std::string_view val = trim_sv(item.substr(colon + 1));
    if (prop.empty() || val.empty()) {
      continue;
    }
    bool important = false;
    const std::size_t bang = val.rfind('!');
    if (bang != std::string_view::npos) {
      const std::string suffix = ascii_lower_str(trim_sv(val.substr(bang + 1)));
      if (suffix == "important") {
        important = true;
        val = trim_sv(val.substr(0, bang));
      }
    }
    if (val.empty()) {
      continue;
    }
    // XML attribute values cannot contain raw unescaped '"' if delimited by '"'; normalize inner '"' to '\''.
    std::string clean_val(val);
    for (char& ch : clean_val) {
      if (ch == '"') {
        ch = '\'';
      }
    }
    decls.push_back(CssDeclaration{prop, std::move(clean_val), important});
  }
  return decls;
}

void parse_stylesheet(std::string_view raw_css, std::vector<CssRule>& rules,
                      std::uint32_t& rule_counter) {
  const std::string css = strip_css_comments_and_cdata(raw_css);
  std::size_t i = 0;
  while (i < css.size()) {
    while (i < css.size() && is_ascii_space(css[i])) {
      ++i;
    }
    if (i >= css.size()) {
      break;
    }
    if (css[i] == '@') {
      // Skip @import ...; or @keyframes / @font-face / @media { ... }
      while (i < css.size() && css[i] != ';' && css[i] != '{') {
        ++i;
      }
      if (i < css.size() && css[i] == ';') {
        ++i;
      } else if (i < css.size() && css[i] == '{') {
        int depth = 1;
        ++i;
        while (i < css.size() && depth > 0) {
          if (css[i] == '{') {
            ++depth;
          } else if (css[i] == '}') {
            --depth;
          }
          ++i;
        }
      }
      continue;
    }

    const std::size_t brace_open = css.find('{', i);
    if (brace_open == std::string::npos) {
      break;
    }
    const std::string_view selector_group =
        trim_sv(std::string_view(css).substr(i, brace_open - i));

    int depth = 1;
    std::size_t j = brace_open + 1;
    while (j < css.size() && depth > 0) {
      if (css[j] == '{') {
        ++depth;
      } else if (css[j] == '}') {
        --depth;
      }
      ++j;
    }
    if (depth != 0) {
      break;
    }
    const std::string_view body =
        std::string_view(css).substr(brace_open + 1, (j - 1) - (brace_open + 1));
    i = j;

    std::vector<CssDeclaration> decls = parse_declarations(body);
    // Keep only supported SVG presentation properties.
    std::vector<CssDeclaration> filtered;
    filtered.reserve(decls.size());
    for (CssDeclaration& d : decls) {
      if (is_supported_presentation_attr(d.property)) {
        filtered.push_back(std::move(d));
      }
    }
    if (filtered.empty()) {
      continue;
    }

    std::size_t s_pos = 0;
    while (s_pos <= selector_group.size()) {
      const std::size_t comma = selector_group.find(',', s_pos);
      const std::string_view one_sel =
          comma == std::string_view::npos ? selector_group.substr(s_pos)
                                          : selector_group.substr(s_pos, comma - s_pos);
      CssSelector parsed_sel;
      if (parse_css_selector(one_sel, parsed_sel)) {
        rules.push_back(CssRule{std::move(parsed_sel), filtered, ++rule_counter});
      }
      if (comma == std::string_view::npos) {
        break;
      }
      s_pos = comma + 1;
    }
  }
}

bool compound_matches_element(const CompoundSelector& comp, const ElementContext& el) noexcept {
  if (!comp.tag.empty() && comp.tag != el.tag_lower) {
    return false;
  }
  if (!comp.id.empty() && comp.id != el.id) {
    return false;
  }
  for (const std::string& cls : comp.classes) {
    if (std::find(el.classes.begin(), el.classes.end(), cls) == el.classes.end()) {
      return false;
    }
  }
  return true;
}

bool selector_matches_stack(const CssSelector& sel,
                            const std::vector<ElementContext>& stack) noexcept {
  if (sel.chain.empty() || stack.size() < sel.chain.size()) {
    return false;
  }
  std::int64_t stack_idx = static_cast<std::int64_t>(stack.size()) - 1;
  std::int64_t sel_idx = static_cast<std::int64_t>(sel.chain.size()) - 1;
  if (!compound_matches_element(sel.chain[static_cast<std::size_t>(sel_idx)],
                                stack[static_cast<std::size_t>(stack_idx)])) {
    return false;
  }
  --sel_idx;
  --stack_idx;

  while (sel_idx >= 0) {
    const CompoundSelector& needed = sel.chain[static_cast<std::size_t>(sel_idx)];
    if (needed.child_combinator_to_next) {
      if (stack_idx < 0 ||
          !compound_matches_element(needed, stack[static_cast<std::size_t>(stack_idx)])) {
        return false;
      }
      --sel_idx;
      --stack_idx;
    } else {
      bool found = false;
      while (stack_idx >= 0) {
        if (compound_matches_element(needed, stack[static_cast<std::size_t>(stack_idx)])) {
          found = true;
          --stack_idx;
          break;
        }
        --stack_idx;
      }
      if (!found) {
        return false;
      }
      --sel_idx;
    }
  }
  return true;
}

struct XmlAttr {
  std::string raw_name;
  std::string lower_name;
  std::string value;
  char quote = '"';
};

std::vector<std::string> split_classes(std::string_view class_attr) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i < class_attr.size()) {
    while (i < class_attr.size() && is_ascii_space(class_attr[i])) {
      ++i;
    }
    const std::size_t start = i;
    while (i < class_attr.size() && !is_ascii_space(class_attr[i])) {
      ++i;
    }
    if (i > start) {
      out.emplace_back(class_attr.substr(start, i - start));
    }
  }
  return out;
}

bool parse_xml_start_tag_attrs(std::string_view attr_region, std::vector<XmlAttr>& attrs) {
  attrs.clear();
  std::size_t i = 0;
  while (i < attr_region.size()) {
    while (i < attr_region.size() && is_ascii_space(attr_region[i])) {
      ++i;
    }
    if (i >= attr_region.size()) {
      break;
    }
    const std::size_t name_start = i;
    while (i < attr_region.size() && !is_ascii_space(attr_region[i]) && attr_region[i] != '=' &&
           attr_region[i] != '/' && attr_region[i] != '>') {
      ++i;
    }
    if (i == name_start) {
      return false;
    }
    const std::string_view raw_name = attr_region.substr(name_start, i - name_start);
    while (i < attr_region.size() && is_ascii_space(attr_region[i])) {
      ++i;
    }
    if (i >= attr_region.size() || attr_region[i] != '=') {
      return false;
    }
    ++i;
    while (i < attr_region.size() && is_ascii_space(attr_region[i])) {
      ++i;
    }
    if (i >= attr_region.size() || (attr_region[i] != '"' && attr_region[i] != '\'')) {
      return false;
    }
    const char q = attr_region[i++];
    const std::size_t val_start = i;
    while (i < attr_region.size() && attr_region[i] != q) {
      ++i;
    }
    if (i >= attr_region.size()) {
      return false;
    }
    const std::string_view val = attr_region.substr(val_start, i - val_start);
    ++i;
    attrs.push_back(
        XmlAttr{std::string(raw_name), ascii_lower_str(raw_name), std::string(val), q});
  }
  return true;
}

std::size_t find_tag_end(std::string_view xml, std::size_t open_lt) noexcept {
  char quote = '\0';
  for (std::size_t i = open_lt + 1; i < xml.size(); ++i) {
    const char ch = xml[i];
    if (quote != '\0') {
      if (ch == quote) {
        quote = '\0';
      }
    } else if (ch == '"' || ch == '\'') {
      quote = ch;
    } else if (ch == '>') {
      return i;
    }
  }
  return std::string_view::npos;
}

struct ResolvedProperty {
  std::string property;
  std::string value;
  std::uint64_t specificity_rank = 0;
};

std::uint64_t make_rank(bool important, const CssSelector& sel, std::uint32_t order) noexcept {
  const std::uint64_t imp = important ? 1ULL : 0ULL;
  const std::uint64_t ids = std::min<std::uint64_t>(sel.id_count, 0xFFULL);
  const std::uint64_t cls = std::min<std::uint64_t>(sel.class_count, 0xFFULL);
  const std::uint64_t tags = std::min<std::uint64_t>(sel.tag_count, 0xFFULL);
  return (imp << 56U) | (ids << 48U) | (cls << 40U) | (tags << 32U) |
         static_cast<std::uint64_t>(order);
}

}  // namespace

std::string inline_svg_styles(std::string_view svg_xml) {
  if (find_icase(svg_xml, "<style") == std::string_view::npos) {
    return std::string(svg_xml);
  }

  // Pass 1: Extract all <style>...</style> CSS rules in document order.
  std::vector<CssRule> rules;
  std::uint32_t rule_counter = 0;
  {
    std::size_t pos = 0;
    while (pos < svg_xml.size()) {
      const std::size_t st_open = find_icase(svg_xml, "<style", pos);
      if (st_open == std::string_view::npos) {
        break;
      }
      const char next_ch = (st_open + 6 < svg_xml.size()) ? svg_xml[st_open + 6] : '\0';
      if (!is_ascii_space(next_ch) && next_ch != '>' && next_ch != '/') {
        pos = st_open + 6;
        continue;
      }
      const std::size_t open_gt = find_tag_end(svg_xml, st_open);
      if (open_gt == std::string_view::npos) {
        break;
      }
      if (open_gt > st_open && svg_xml[open_gt - 1] == '/') {
        pos = open_gt + 1;
        continue;
      }
      const std::size_t st_close = find_icase(svg_xml, "</style", open_gt + 1);
      if (st_close == std::string_view::npos) {
        break;
      }
      const std::string_view css_body = svg_xml.substr(open_gt + 1, st_close - (open_gt + 1));
      parse_stylesheet(css_body, rules, rule_counter);
      const std::size_t close_gt = find_tag_end(svg_xml, st_close);
      pos = (close_gt == std::string_view::npos) ? svg_xml.size() : (close_gt + 1);
    }
  }

  if (rules.empty()) {
    return std::string(svg_xml);
  }

  // Pass 2: Stream through XML tags maintaining open ancestor stack and inlining matched attributes.
  std::string out;
  out.reserve(svg_xml.size() + 256U);
  std::vector<ElementContext> stack;

  std::size_t cursor = 0;
  while (cursor < svg_xml.size()) {
    const std::size_t lt = svg_xml.find('<', cursor);
    if (lt == std::string_view::npos) {
      out.append(svg_xml.substr(cursor));
      break;
    }
    out.append(svg_xml.substr(cursor, lt - cursor));

    // XML comments <!-- ... -->
    if (svg_xml.substr(lt).starts_with("<!--")) {
      const std::size_t end_c = svg_xml.find("-->", lt + 4);
      if (end_c == std::string_view::npos) {
        out.append(svg_xml.substr(lt));
        break;
      }
      out.append(svg_xml.substr(lt, (end_c + 3) - lt));
      cursor = end_c + 3;
      continue;
    }

    // CDATA <![CDATA[ ... ]]>
    if (svg_xml.substr(lt).starts_with("<![CDATA[")) {
      const std::size_t end_cd = svg_xml.find("]]>", lt + 9);
      if (end_cd == std::string_view::npos) {
        out.append(svg_xml.substr(lt));
        break;
      }
      out.append(svg_xml.substr(lt, (end_cd + 3) - lt));
      cursor = end_cd + 3;
      continue;
    }

    // Processing instruction <?...?> or declaration <!DOCTYPE ...>
    if (lt + 1 < svg_xml.size() && (svg_xml[lt + 1] == '?' || svg_xml[lt + 1] == '!')) {
      const std::size_t gt = find_tag_end(svg_xml, lt);
      if (gt == std::string_view::npos) {
        out.append(svg_xml.substr(lt));
        break;
      }
      out.append(svg_xml.substr(lt, (gt + 1) - lt));
      cursor = gt + 1;
      continue;
    }

    const std::size_t gt = find_tag_end(svg_xml, lt);
    if (gt == std::string_view::npos) {
      out.append(svg_xml.substr(lt));
      break;
    }

    // Closing tag </tag>
    if (lt + 1 < svg_xml.size() && svg_xml[lt + 1] == '/') {
      const std::string_view close_name =
          strip_xml_prefix(trim_sv(svg_xml.substr(lt + 2, gt - (lt + 2))));
      const std::string close_lower = ascii_lower_str(close_name);
      if (!stack.empty()) {
        for (auto it = stack.end(); it != stack.begin();) {
          --it;
          if (it->tag_lower == close_lower) {
            stack.erase(it, stack.end());
            break;
          }
        }
      }
      out.append(svg_xml.substr(lt, (gt + 1) - lt));
      cursor = gt + 1;
      continue;
    }

    // Start or self-closing tag <tag ...> / <tag .../>
    std::string_view inside = svg_xml.substr(lt + 1, gt - (lt + 1));
    bool self_closing = false;
    std::string_view trimmed_inside = trim_sv(inside);
    if (!trimmed_inside.empty() && trimmed_inside.back() == '/') {
      self_closing = true;
      trimmed_inside.remove_suffix(1);
    }

    std::size_t name_end = 0;
    while (name_end < trimmed_inside.size() && !is_ascii_space(trimmed_inside[name_end])) {
      ++name_end;
    }
    const std::string_view raw_tag_name = trimmed_inside.substr(0, name_end);
    const std::string local_tag_lower = ascii_lower_str(strip_xml_prefix(raw_tag_name));
    const std::string_view attr_part =
        name_end < trimmed_inside.size() ? trimmed_inside.substr(name_end) : std::string_view{};

    // Strip <style>...</style> block contents after extraction so SkSVGDOM doesn't re-parse them.
    if (local_tag_lower == "style" && !self_closing) {
      const std::size_t st_close = find_icase(svg_xml, "</style", gt + 1);
      if (st_close != std::string_view::npos) {
        const std::size_t close_gt = find_tag_end(svg_xml, st_close);
        if (close_gt != std::string_view::npos) {
          cursor = close_gt + 1;
          continue;
        }
      }
    }

    std::vector<XmlAttr> attrs;
    if (!parse_xml_start_tag_attrs(attr_part, attrs)) {
      // Unrecognized attribute syntax: emit tag verbatim and still track stack conservatively.
      if (!self_closing && !local_tag_lower.empty()) {
        stack.push_back(ElementContext{local_tag_lower, {}, {}});
      }
      out.append(svg_xml.substr(lt, (gt + 1) - lt));
      cursor = gt + 1;
      continue;
    }

    ElementContext ctx;
    ctx.tag_lower = local_tag_lower;
    std::unordered_set<std::string> inline_style_props;
    for (const XmlAttr& a : attrs) {
      if (a.lower_name == "id") {
        ctx.id = a.value;
      } else if (a.lower_name == "class") {
        ctx.classes = split_classes(a.value);
      } else if (a.lower_name == "style") {
        for (const CssDeclaration& d : parse_declarations(a.value)) {
          inline_style_props.insert(d.property);
        }
      }
    }

    stack.push_back(std::move(ctx));

    std::vector<ResolvedProperty> resolved;
    for (const CssRule& rule : rules) {
      if (!selector_matches_stack(rule.selector, stack)) {
        continue;
      }
      for (const CssDeclaration& decl : rule.declarations) {
        if (inline_style_props.find(decl.property) != inline_style_props.end()) {
          continue;  // Never overwrite higher-priority inline style="..." properties.
        }
        const std::uint64_t rank = make_rank(decl.important, rule.selector, rule.order);
        auto existing = std::find_if(resolved.begin(), resolved.end(),
                                     [&](const ResolvedProperty& rp) {
                                       return rp.property == decl.property;
                                     });
        if (existing == resolved.end()) {
          resolved.push_back(ResolvedProperty{decl.property, decl.value, rank});
        } else if (rank >= existing->specificity_rank) {
          existing->value = decl.value;
          existing->specificity_rank = rank;
        }
      }
    }

    if (resolved.empty()) {
      out.append(svg_xml.substr(lt, (gt + 1) - lt));
    } else {
      for (const ResolvedProperty& rp : resolved) {
        auto attr_it = std::find_if(attrs.begin(), attrs.end(), [&](const XmlAttr& a) {
          return a.lower_name == rp.property;
        });
        if (attr_it != attrs.end()) {
          // Only fill when element doesn't already override via explicit presentation attribute,
          // OR wait: in SVG/CSS cascade, stylesheet <style> rules DO override presentation attrs,
          // EXCEPT if an element has no conflict; updating existing attr prevents duplicate XML attrs.
          attr_it->value = rp.value;
          attr_it->quote = '"';
        } else {
          attrs.push_back(XmlAttr{rp.property, rp.property, rp.value, '"'});
        }
      }
      out.push_back('<');
      out.append(raw_tag_name);
      for (const XmlAttr& a : attrs) {
        out.push_back(' ');
        out.append(a.raw_name);
        out.push_back('=');
        out.push_back(a.quote);
        out.append(a.value);
        out.push_back(a.quote);
      }
      if (self_closing) {
        out.append("/>");
      } else {
        out.push_back('>');
      }
    }

    if (self_closing) {
      stack.pop_back();
    }
    cursor = gt + 1;
  }

  return out;
}

}  // namespace yacut::vector
