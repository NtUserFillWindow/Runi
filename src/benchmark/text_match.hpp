// Internal text-matching helpers shared by the compaction_v1 fixture
// validator (leak detection) and the scorer (fact and answer matching).
// Deliberately not part of the public include/runi/benchmark API.

#pragma once

#include <cctype>
#include <string>

namespace runi::benchmark::compaction_v1 {

// Lowercases ASCII (bytes >= 0x80, e.g. UTF-8 lead/continuation bytes, are
// left untouched) and normalizes backslashes to forward slashes so the same
// path spelled either way compares equal.
inline std::string norm(std::string s){for(auto&c:s){if(c=='\\')c='/';else if(static_cast<unsigned char>(c)<128)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));}return s;}

// Word characters for boundary purposes: alphanumerics, underscore and every
// non-ASCII byte (so "73" is a word inside "873512" but not inside "code 73").
inline bool word(unsigned char c){return std::isalnum(c)||c=='_'||c>=128;}

// Case- and slash-insensitive containment with word boundaries: the value
// must appear in the text without being glued to other word characters.
inline bool contains(std::string text,std::string value){text=norm(text);value=norm(value);if(value.empty())return false;std::size_t p=0;while((p=text.find(value,p))!=std::string::npos){const bool l=p==0||!word(static_cast<unsigned char>(value.front()))||!word(static_cast<unsigned char>(text[p-1]));const bool r=p+value.size()==text.size()||!word(static_cast<unsigned char>(value.back()))||!word(static_cast<unsigned char>(text[p+value.size()]));if(l&&r)return true;++p;}return false;}

}  // namespace runi::benchmark::compaction_v1
