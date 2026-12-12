/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 * This file is part of the PhotoX vendored copy of libcdr (MPL 2.0, see
 * ../COPYING.MPL).  It is an addition, not part of upstream libcdr 0.1.9.
 *
 * libcdr reads the CorelDRAW X6+ text style strings, which are little JSON
 * documents, through boost::property_tree.  PhotoX builds without boost (see
 * third_party/README.md), so this file answers the few queries the parser
 * makes ("does this path exist", "what string / unsigned sits there") from
 * jsmn's flat token list instead.
 *
 * Only the subset CorelDRAW writes is understood: objects, strings, numbers
 * and booleans.  Anything else makes parse() fail, which is exactly what the
 * property_tree code did too (it threw and the style was ignored).
 */
#ifndef LIBcdr_SIMPLE_JSON_H
#define LIBcdr_SIMPLE_JSON_H

#define JSMN_STATIC          /* header only: no separate translation unit */
#define JSMN_PARENT_LINKS    /* every token knows its container */
#include "jsmn.h"

#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace libcdr
{

class SimpleJson
{
public:
  SimpleJson() : m_text(), m_tokens() {}

  bool parse(const std::string &text)
  {
    m_text = text;
    m_tokens.assign(m_text.size() + 1, jsmntok_t());
    jsmn_parser parser;
    jsmn_init(&parser);
    const int count = jsmn_parse(&parser, m_text.c_str(), m_text.size(),
                                 m_tokens.data(), (unsigned)m_tokens.size());
    if (count <= 0 || m_tokens[0].type != JSMN_OBJECT)
    {
      m_tokens.clear();
      m_text.clear();
      return false;
    }
    m_tokens.resize((std::size_t)count);
    return true;
  }

  bool valid() const { return !m_tokens.empty(); }

  /// Token index of a dotted path ("character.latin.font"), -1 when absent.
  int find(const std::string &path) const
  {
    if (m_tokens.empty() || m_tokens[0].type != JSMN_OBJECT)
      return -1;

    int object = 0;
    std::string::size_type begin = 0;
    while (begin <= path.size())
    {
      const std::string::size_type dot = path.find('.', begin);
      const std::string key = path.substr(
          begin, dot == std::string::npos ? std::string::npos : dot - begin);

      const int keyIndex = findKey(object, key);
      if (keyIndex < 0)
        return -1;

      const int valueIndex = keyIndex + 1;   /* jsmn: the value follows its key */
      if ((std::size_t)valueIndex >= m_tokens.size())
        return -1;
      if (dot == std::string::npos)
        return valueIndex;

      if (m_tokens[(std::size_t)valueIndex].type != JSMN_OBJECT)
        return -1;
      object = valueIndex;
      begin = dot + 1;
    }
    return -1;
  }

  bool has(const std::string &path) const { return find(path) >= 0; }

  std::optional<std::string> getString(const std::string &path) const
  {
    const int index = find(path);
    if (index < 0)
      return std::nullopt;
    const jsmntok_t &token = m_tokens[(std::size_t)index];
    if (token.type != JSMN_STRING && token.type != JSMN_PRIMITIVE)
      return std::nullopt;
    return unescape(text(token));
  }

  /// property_tree's get<unsigned>() accepted both 12 and "12" - so does this.
  std::optional<unsigned> getUnsigned(const std::string &path) const
  {
    const std::optional<std::string> value = getString(path);
    if (!value || value->empty())
      return std::nullopt;
    char *end = nullptr;
    const unsigned long parsed = std::strtoul(value->c_str(), &end, 10);
    if (end == value->c_str())
      return std::nullopt;
    return (unsigned)parsed;
  }

private:
  int findKey(int object, const std::string &key) const
  {
    for (std::size_t i = 0; i < m_tokens.size(); ++i)
    {
      if (m_tokens[i].type != JSMN_STRING || m_tokens[i].parent != object)
        continue;
      if (text(m_tokens[i]) == key)
        return (int)i;
    }
    return -1;
  }

  std::string text(const jsmntok_t &token) const
  {
    if (token.start < 0 || token.end < token.start
        || (std::size_t)token.end > m_text.size())
      return std::string();
    return m_text.substr((std::size_t)token.start,
                         (std::size_t)(token.end - token.start));
  }

  static std::string unescape(const std::string &value)
  {
    std::string result;
    result.reserve(value.size());
    for (std::string::size_type i = 0; i < value.size(); ++i)
    {
      if (value[i] != '\\' || i + 1 >= value.size())
      {
        result += value[i];
        continue;
      }
      const char escape = value[++i];
      switch (escape)
      {
      case 'n':
        result += '\n';
        break;
      case 'r':
        result += '\r';
        break;
      case 't':
        result += '\t';
        break;
      case 'b':
        result += '\b';
        break;
      case 'f':
        result += '\f';
        break;
      case 'u':
      {
        if (i + 4 >= value.size())
          return result;
        unsigned code = 0;
        for (int digit = 0; digit < 4; ++digit)
        {
          const char c = value[++i];
          code <<= 4;
          if (c >= '0' && c <= '9')
            code |= (unsigned)(c - '0');
          else if (c >= 'a' && c <= 'f')
            code |= (unsigned)(c - 'a' + 10);
          else if (c >= 'A' && c <= 'F')
            code |= (unsigned)(c - 'A' + 10);
          else
            return result;
        }
        if (code < 0x80)
          result += (char)code;
        else if (code < 0x800)
        {
          result += (char)(0xc0 | (code >> 6));
          result += (char)(0x80 | (code & 0x3f));
        }
        else
        {
          result += (char)(0xe0 | (code >> 12));
          result += (char)(0x80 | ((code >> 6) & 0x3f));
          result += (char)(0x80 | (code & 0x3f));
        }
        break;
      }
      default:
        result += escape;   /* \" \\ \/ and anything unexpected */
        break;
      }
    }
    return result;
  }

  std::string m_text;
  std::vector<jsmntok_t> m_tokens;
};

} // namespace libcdr

#endif /* LIBcdr_SIMPLE_JSON_H */
