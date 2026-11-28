/**
 * @file luminousgridstatus.h
 * @brief The grid status news at login as one line of plain text.
 *
 * $LicenseInfo:firstyear=2026&license=fsviewerlgpl$
 * Luminous Viewer Source Code
 * Copyright (C) 2026, Catten Carter
 * Based on the Phoenix Firestorm Viewer, Copyright (C) 2026,
 * The Phoenix Firestorm Project, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * http://www.firestormviewer.org
 * $/LicenseInfo$
 */
#ifndef LUMINOUS_GRID_STATUS_H
#define LUMINOUS_GRID_STATUS_H

#include <cstdlib>
#include <string>

/// Text for the grid status news that `AutoQueryGridStatus` puts in nearby
/// chat at login (`downloadGridstatusComplete` in llstartup.cpp). The feed
/// (`AutoQueryGridStatusURL`, RSS 2.0) sends an item's description as HTML
/// escaped once more inside the XML, one paragraph per update of the
/// incident, newest first:
///
///     &lt;p&gt;&lt;small&gt;Nov &lt;var data-var=&apos;date&apos;&gt;18&lt;/var&gt;,
///     &lt;var data-var=&apos;time&apos;&gt;06:46&lt;/var&gt; PST&lt;/small&gt;&lt;br&gt;
///     &lt;strong&gt;Resolved&lt;/strong&gt; - This incident has been resolved.&lt;/p&gt;...
///
/// which becomes "Nov 18, 06:46 PST Resolved - This incident has been
/// resolved.". Text without markup or references comes through unchanged,
/// apart from white space.
namespace LuminousGridStatus
{
    /// Appends Unicode code point `code` to `out` as UTF-8.
    inline void appendUtf8(std::string& out, unsigned long code)
    {
        if (code < 0x80)
        {
            out += (char)code;
        }
        else if (code < 0x800)
        {
            out += (char)(0xC0 | (code >> 6));
            out += (char)(0x80 | (code & 0x3F));
        }
        else if (code < 0x10000)
        {
            out += (char)(0xE0 | (code >> 12));
            out += (char)(0x80 | ((code >> 6) & 0x3F));
            out += (char)(0x80 | (code & 0x3F));
        }
        else
        {
            out += (char)(0xF0 | (code >> 18));
            out += (char)(0x80 | ((code >> 12) & 0x3F));
            out += (char)(0x80 | ((code >> 6) & 0x3F));
            out += (char)(0x80 | (code & 0x3F));
        }
    }

    /// What a character reference stands for, as UTF-8, from its name between
    /// '&' and ';': a number (`#39`, `#x27`) or one of the names below. Empty
    /// when it is neither; a no-break space is a plain space.
    inline std::string referenceText(const std::string& name)
    {
        if (name.size() > 1 && name[0] == '#')
        {
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const std::string digits = name.substr(hex ? 2 : 1);
            if (digits.empty() || digits.size() > 8)
            {
                return std::string();
            }
            for (char c : digits)
            {
                const bool digit = c >= '0' && c <= '9';
                const bool hexLetter = (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                if (!digit && !(hex && hexLetter))
                {
                    return std::string();
                }
            }
            const unsigned long code = strtoul(digits.c_str(), nullptr, hex ? 16 : 10);
            if (code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
            {
                return std::string();
            }
            if (code == 0xA0)
            {
                return " ";
            }
            std::string text;
            appendUtf8(text, code);
            return text;
        }

        static const struct
        {
            const char* name;
            const char* text;
        } NAMED[] = {
            { "lt", "<" }, { "gt", ">" }, { "amp", "&" }, { "quot", "\"" }, { "apos", "'" },
            { "nbsp", " " },
            { "ndash", "\xE2\x80\x93" }, { "mdash", "\xE2\x80\x94" },
            { "lsquo", "\xE2\x80\x98" }, { "rsquo", "\xE2\x80\x99" },
            { "ldquo", "\xE2\x80\x9C" }, { "rdquo", "\xE2\x80\x9D" },
            { "hellip", "\xE2\x80\xA6" },
        };
        for (const auto& entry : NAMED)
        {
            if (name == entry.name)
            {
                return entry.text;
            }
        }
        return std::string();
    }

    /// `text` with its character references replaced, once: "&amp;lt;"
    /// becomes "&lt;". A '&' that starts no known reference stays.
    inline std::string decodeEntities(const std::string& text)
    {
        std::string out;
        out.reserve(text.size());
        size_t pos = 0;
        while (pos < text.size())
        {
            const size_t amp = text.find('&', pos);
            if (amp == std::string::npos)
            {
                out.append(text, pos, std::string::npos);
                break;
            }
            out.append(text, pos, amp - pos);
            const size_t semi = text.find(';', amp + 1);
            if (semi != std::string::npos && semi - amp - 1 <= 10)
            {
                const std::string replacement = referenceText(text.substr(amp + 1, semi - amp - 1));
                if (!replacement.empty())
                {
                    out += replacement;
                    pos = semi + 1;
                    continue;
                }
            }
            out += '&';
            pos = amp + 1;
        }
        return out;
    }

    /// `text` lower-cased, ASCII letters only, so that positions stay.
    inline std::string asciiLower(const std::string& text)
    {
        std::string lower = text;
        for (char& c : lower)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = (char)(c - 'A' + 'a');
            }
        }
        return lower;
    }

    /// `text` with each run of white space as one space, trimmed.
    inline std::string oneLine(const std::string& text)
    {
        std::string line;
        line.reserve(text.size());
        bool pendingSpace = false;
        for (char c : text)
        {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')
            {
                pendingSpace = !line.empty();
                continue;
            }
            if (pendingSpace)
            {
                line += ' ';
                pendingSpace = false;
            }
            line += c;
        }
        return line;
    }

    /// Whether a tag of this name (lower case) breaks the line, so that it
    /// stands as a space; other tags (small, var, strong, a, ...) just go.
    inline bool isBreakingTag(const std::string& name)
    {
        static const char* const BREAKING[] = {
            "br", "p", "div", "li", "ul", "ol", "tr", "td", "th", "table", "hr",
            "h1", "h2", "h3", "h4", "h5", "h6", "blockquote", "pre",
        };
        for (const char* breaking : BREAKING)
        {
            if (name == breaking)
            {
                return true;
            }
        }
        return false;
    }

    /// An HTML fragment as one line of plain text: tags removed (those that
    /// break the line as a space), then character references replaced, white
    /// space collapsed. A '<' that starts no tag ("< 5 min") stays.
    inline std::string htmlText(const std::string& html)
    {
        std::string stripped;
        stripped.reserve(html.size());
        size_t pos = 0;
        while (pos < html.size())
        {
            if (html[pos] == '<' && pos + 1 < html.size())
            {
                const char next = html[pos + 1];
                const bool letter = (next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z');
                const size_t close = html.find('>', pos + 1);
                if ((letter || next == '/' || next == '!') && close != std::string::npos)
                {
                    size_t nameStart = pos + 1;
                    if (next == '/')
                    {
                        ++nameStart;
                    }
                    size_t nameEnd = nameStart;
                    while (nameEnd < close && ((html[nameEnd] >= 'a' && html[nameEnd] <= 'z') ||
                                               (html[nameEnd] >= 'A' && html[nameEnd] <= 'Z') ||
                                               (html[nameEnd] >= '0' && html[nameEnd] <= '9')))
                    {
                        ++nameEnd;
                    }
                    if (isBreakingTag(asciiLower(html.substr(nameStart, nameEnd - nameStart))))
                    {
                        stripped += ' ';
                    }
                    pos = close + 1;
                    continue;
                }
            }
            stripped += html[pos++];
        }
        return oneLine(decodeEntities(stripped));
    }

    /// The newest update in a description's HTML (already unescaped from
    /// the XML): the text of its first paragraph that has any; all of its
    /// text when it has no paragraphs.
    inline std::string newestUpdate(const std::string& html)
    {
        const std::string lower = asciiLower(html);
        size_t start = 0;
        size_t end;
        while ((end = lower.find("</p>", start)) != std::string::npos)
        {
            const std::string text = htmlText(html.substr(start, end - start));
            if (!text.empty())
            {
                return text;
            }
            start = end + 4;
        }
        return htmlText(html.substr(start));
    }

    /// An item's title, from the text between its tags.
    inline std::string titleText(const std::string& raw)
    {
        return htmlText(decodeEntities(raw));
    }

    /// An item's description, from the text between its tags: its newest
    /// update as one line.
    inline std::string descriptionText(const std::string& raw)
    {
        return newestUpdate(decodeEntities(raw));
    }

    /// An item's link, from the text between its tags.
    inline std::string linkText(const std::string& raw)
    {
        return oneLine(decodeEntities(raw));
    }
}

#endif // LUMINOUS_GRID_STATUS_H
