package main

import (
	"regexp"
	"strconv"
	"strings"
	"unicode"
	"unicode/utf8"
)

// hcSummary contains display text only. No attribute participates in routing.
type hcSummary struct {
	Message             bool
	Sender, Body, Reach string
	Truncated           bool
}

const hcSummaryLimit = 256 * 1024

var hcAddressPattern = regexp.MustCompile(`^(?:[a-zA-Z0-9_.-]+/)?t[0-9][0-9a-zA-Z]*$`)

// hcStripANSI marks escapes so an escape inside an attribute cannot silently
// turn an invalid attribute into a valid one. The marker is removed on display.
func hcStripANSI(s string) string {
	var out strings.Builder
	for i := 0; i < len(s); {
		r, size := utf8.DecodeRuneInString(s[i:])
		i += size
		if r == '\x1b' && i < len(s) {
			switch s[i] {
			case '[':
				r = '\u009b'
				i++
			case ']':
				r = '\u009d'
				i++
			}
		}
		switch r {
		case '\u009b':
			for i < len(s) {
				b := s[i]
				i++
				if b >= 0x40 && b <= 0x7e {
					break
				}
			}
			out.WriteByte(0)
		case '\u009d':
			for i < len(s) {
				r, size := utf8.DecodeRuneInString(s[i:])
				i += size
				if r == '\a' || r == '\u009c' {
					break
				}
				if r == '\x1b' && i < len(s) && s[i] == '\\' {
					i++
					break
				}
			}
			out.WriteByte(0)
		default:
			if r != utf8.RuneError || size > 1 {
				out.WriteRune(r)
			}
		}
	}
	return out.String()
}

func hcDisplay(s string, multiline bool) string {
	var out strings.Builder
	for i := 0; i < len(s); {
		if s[i] == '&' {
			end := strings.IndexByte(s[i:min(len(s), i+16)], ';')
			if end > 0 {
				entity := s[i+1 : i+end]
				var r rune
				switch entity {
				case "amp":
					r = '&'
				case "lt":
					r = '<'
				case "gt":
					r = '>'
				case "quot":
					r = '"'
				case "apos":
					r = '\''
				default:
					if strings.HasPrefix(entity, "#") {
						digits, base := entity[1:], 10
						if strings.HasPrefix(digits, "x") {
							digits, base = digits[1:], 16
						}
						if n, err := strconv.ParseUint(digits, base, 32); err == nil && utf8.ValidRune(rune(n)) {
							r = rune(n)
						}
					}
				}
				if r != 0 || entity == "#0" || entity == "#x0" {
					out.WriteRune(r)
					i += end + 1
					continue
				}
			}
		}
		out.WriteByte(s[i])
		i++
	}
	return strings.TrimSpace(strings.Map(func(r rune) rune {
		if multiline && (r == '\n' || r == '\t') {
			return r
		}
		if unicode.IsControl(r) || r >= 0x202a && r <= 0x202e || r >= 0x2066 && r <= 0x2069 || r == 0x200e || r == 0x200f || r == 0x061c {
			return -1
		}
		return r
	}, out.String()))
}

func hcFormatSpace(b byte) bool { return b == ' ' || b == '\t' || b == '\n' || b == '\r' }
func hcNameByte(b byte) bool {
	return b >= 'a' && b <= 'z' || b >= 'A' && b <= 'Z' || b >= '0' && b <= '9' || b == '_' || b == '-' || b == ':'
}

type hcOpening struct {
	end                            int
	from, reach                    string
	complete, selfClosing, invalid bool
}

// hcOpen reads quoted attributes and preserves only fully received values.
func hcOpen(s string, start int) hcOpening {
	i := start + 3
	var tag hcOpening
	seen := map[string]bool{}
	for i < len(s) {
		if s[i] == '>' {
			tag.end, tag.complete = i+1, true
			return tag
		}
		if strings.HasPrefix(s[i:], "/>") {
			tag.end, tag.complete, tag.selfClosing = i+2, true, true
			return tag
		}
		if !hcFormatSpace(s[i]) {
			tag.invalid = true
			return tag
		}
		for i < len(s) && hcFormatSpace(s[i]) {
			i++
		}
		if i == len(s) {
			return tag
		}
		if s[i] == '>' || strings.HasPrefix(s[i:], "/>") {
			continue
		}
		begin := i
		for i < len(s) && hcNameByte(s[i]) {
			i++
		}
		if i == begin {
			tag.invalid = true
			return tag
		}
		name := s[begin:i]
		if seen[name] {
			tag.invalid = true
			return tag
		}
		seen[name] = true
		for i < len(s) && hcFormatSpace(s[i]) {
			i++
		}
		if i == len(s) {
			return tag
		}
		if s[i] != '=' {
			tag.invalid = true
			return tag
		}
		i++
		for i < len(s) && hcFormatSpace(s[i]) {
			i++
		}
		if i == len(s) {
			return tag
		}
		quote := s[i]
		if quote != '"' && quote != '\'' {
			tag.invalid = true
			return tag
		}
		i++
		end := strings.IndexByte(s[i:], quote)
		if end < 0 {
			return tag
		}
		value := s[i : i+end]
		if strings.ContainsAny(value, "\x00<") {
			tag.invalid = true
			return tag
		}
		switch name {
		case "from":
			tag.from = hcDisplay(value, false)
		case "reach":
			tag.reach = hcDisplay(value, false)
		}
		i += end + 1
	}
	return tag
}

func hcSender(from string) string {
	address, name, found := strings.Cut(from, " ")
	if found && hcAddressPattern.MatchString(address) && strings.TrimSpace(name) != "" {
		return strings.TrimSpace(name) + " (" + address + ")"
	}
	return from
}

func hcStart(s string, i int) bool {
	return strings.HasPrefix(s[i:], "<hc") && (i+3 == len(s) || hcFormatSpace(s[i+3]) || s[i+3] == '>' || s[i+3] == '/')
}

// hcNext skips escaped characters and matching backtick runs. A run of a
// different length is literal inside the current code span.
func hcNext(s string, i int, ticks *int) int {
	if s[i] == '\\' && *ticks == 0 && i+1 < len(s) {
		return i + 2
	}
	if s[i] != 96 {
		return i + 1
	}
	end := i + 1
	for end < len(s) && s[end] == 96 {
		end++
	}
	if *ticks == 0 {
		*ticks = end - i
	} else if *ticks == end-i {
		*ticks = 0
	}
	return end
}

// summarizeHC recognizes the first complete message, or a leading partial
// message when explicitly allowed. Input and work are bounded.
func summarizeHC(input string, allowTruncated bool) hcSummary {
	if len(input) > hcSummaryLimit {
		input = input[:hcSummaryLimit]
	}
	s := hcStripANSI(input)
	leading := len(s) - len(strings.TrimLeft(s, " \t\r\n\x00"))
	plain := hcSummary{Body: hcDisplay(s, false)}
	ticks := 0
	for i := 0; i < len(s); {
		if ticks != 0 || !hcStart(s, i) {
			i = hcNext(s, i, &ticks)
			continue
		}
		tag := hcOpen(s, i)
		partial := allowTruncated && i == leading
		if tag.invalid {
			if partial {
				return hcSummary{}
			}
			return plain
		}
		result := hcSummary{Message: true, Sender: hcSender(tag.from), Reach: tag.reach}
		if !tag.complete {
			if partial {
				result.Truncated = true
				return result
			}
			return plain
		}
		if tag.selfClosing {
			return result
		}
		depth, code := 1, 0
		end := len(s)
		for j := tag.end; j < len(s); {
			if code == 0 {
				if strings.HasPrefix(s[j:], "</hc>") {
					depth--
					if depth == 0 {
						result.Body = hcDisplay(s[tag.end:j], true)
						return result
					}
					j += 5
					continue
				}
				if hcStart(s, j) {
					nested := hcOpen(s, j)
					if nested.complete && !nested.invalid {
						if !nested.selfClosing {
							depth++
						}
						j = nested.end
						continue
					}
				}
				if strings.HasPrefix("</hc>", s[j:]) {
					end = j
					break
				}
			}
			j = hcNext(s, j, &code)
		}
		if partial {
			result.Body, result.Truncated = hcDisplay(s[tag.end:end], true), true
			return result
		}
		return plain
	}
	return plain
}

// hcFormattedDisplay formats raw display producers once before the ordinary limits.
// Unwrapped prose retains its existing whitespace and entity semantics.
func hcFormattedDisplay(text string) string {
	if !strings.Contains(text, "<hc") {
		return text
	}
	s := summarizeHC(text, true)
	if !s.Message {
		if s.Body == "" {
			return ""
		}
		return text
	}
	display := s.Body
	if s.Sender != "" {
		display = s.Sender
		if s.Body != "" {
			display += ": " + s.Body
		}
	}
	return display
}

func hcExcerpt(text string, chars int, multiline bool) string {
	return excerpt(hcFormattedDisplay(text), chars, multiline)
}
