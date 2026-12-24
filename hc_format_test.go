package main

import (
	"strings"
	"testing"
	"time"

	"net.potafree/shinphony/hook/internal/notifier"
)

func TestHcFormatVectors(t *testing.T) {
	for _, tc := range []struct {
		name, input             string
		allowTruncated, message bool
		sender, body, reach     string
		truncated               bool
	}{
		{"standard", "<hc from=\"t7 review\">Done.</hc>", false, true, "review (t7)", "Done.", "", false},
		{"reach", "<hc from=\"t7 alex\" reach=\"review later\">Check.</hc>", false, true, "alex (t7)", "Check.", "review later", false},
		{"federated", "<hc from=\"peer-a/t6x worker\">Pass.</hc>", false, true, "worker (peer-a/t6x)", "Pass.", "", false},
		{"bare", "<hc>Hello</hc>", false, true, "", "Hello", "", false},
		{"truncated body", "<hc from=\"t7 review\">Hello", true, true, "review (t7)", "Hello", "", true},
		{"truncated tag", "<hc from=\"t7 re", true, true, "", "", "", true},
		{"complete attribute in truncated tag", "<hc from=\"t7 review\" reach=\"later", true, true, "review (t7)", "", "", true},
		{"nested", "<hc>Outer <hc>Inner</hc> end</hc>", false, true, "", "Outer <hc>Inner</hc> end", "", false},
		{"fence", "````\n< hc > <hc>Example</hc>\n````", false, false, "", "````< hc > <hc>Example</hc>````", "", false},
		{"inline", "`<hc>example</hc>` <hc>actual</hc>", false, true, "", "actual", "", false},
		{"entities", "<hc from='t7 A&amp;B'>&lt;&amp;lt; &#x1F642; &#20013;</hc>", false, true, "A&B (t7)", "<&lt; \U0001f642 \u4e2d", "", false},
		{"ANSI", "\u001b[32m<hc>\u001b]0;hidden\u0007Done.\u001b[0m</hc>", false, true, "", "Done.", "", false},
		{"UTF8", "<hc>\u4e2d\u6587\U0001f642e\u0301</hc>", false, true, "", "\u4e2d\u6587\U0001f642e\u0301", "", false},
		{"Bidi", "<hc>ab\u202ecd&#x2066;&#8238;ef\u0085</hc>", false, true, "", "abcdef", "", false},
		{"self closing", "<hc from='t7'/>", false, true, "t7", "", "", false},
		{"delimiter", "<hclass>plain</hclass>", false, false, "", "<hclass>plain</hclass>", "", false},
		{"escaped", "\\<hc>example</hc>", false, false, "", "\\<hc>example</hc>", "", false},
		{"quoted angle", "<hc from=\"alex > example\">ok</hc>", false, true, "alex > example", "ok", "", false},
		{"duplicate", "<hc from=\"alex\" from=\"example\">x</hc>", false, false, "", "<hc from=\"alex\" from=\"example\">x</hc>", "", false},
		{"plain", "Just &amp; ordinary", false, false, "", "Just & ordinary", "", false},
		{"incomplete reader", "<hc>incomplete", false, false, "", "<hc>incomplete", "", false},
		{"unterminated OSC", "<hc>safe\u001b]hidden</hc>", true, true, "", "safe", "", true},
		{"adjacent", "<hc>first</hc><hc>second</hc>", false, true, "", "first", "", false},
		{"unknown attributes", "<hc id='m42' mode=\"review\">ok</hc>", false, true, "", "ok", "", false},
		{"addr only", "<hc from='t42'>ok</hc>", false, true, "t42", "ok", "", false},
		{"literal code closer", "<hc>`</hc>` end</hc>", false, true, "", "`</hc>` end", "", false},
		{"inline variable", "``<hc/>`<hc/>``", false, false, "", "``<hc/>`<hc/>``", "", false},
		{"ANSI OSC ST", "<hc>A\u001b]hidden\u001b\\B</hc>", false, true, "", "AB", "", false},
		{"ANSI in attribute", "<hc from='t7 \u001b[31mreview'>x</hc>", false, false, "", "<hc from='t7 review'>x</hc>", "", false},
		{"standalone leading truncation", "<hc", true, true, "", "", "", true},
		{"nonleading incomplete", "hello <hc>partial", true, false, "", "hello <hc>partial", "", false},
		{"malformed known leading", "<hc from=bad>x</hc>", true, false, "", "", "", false},
		{"named sender controls", "<hc from='t7 a&#8238;b' reach='&#x2069;later'>c</hc>", false, true, "ab (t7)", "c", "later", false},
		{"duplicate incomplete attribute", "<hc from=\"t7 review\" from=\"t8", true, false, "", "", "", false},
		{"duplicate before value", "<hc from=\"t7 review\" from=", true, false, "", "", "", false},
		{"truncated closing tag", "<hc>Done</hc", true, true, "", "Done", "", true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			got := summarizeHC(tc.input, tc.allowTruncated)
			if got != (hcSummary{tc.message, tc.sender, tc.body, tc.reach, tc.truncated}) {
				t.Errorf("got %+v, want %+v", got, tc)
			}
		})
	}
}

func TestHcMessagePromptAndStopSummaries(t *testing.T) {
	h := notifier.HookInfo{Event: "UserPromptSubmit", Session: "s", Prompt: "<hc from='t7 review' reach='later'>" + strings.Repeat("好", 210) + " !n </hc>"}
	event, ok := agentEventFromHook("claude", h, env(nil))
	if !ok || !event.Armed || event.Kind != "prompt" || event.Body != "review (t7): "+strings.Repeat("好", 187) || !event.valid() {
		t.Fatalf("prompt: %+v", event)
	}
	h.Event, h.Reply = "Stop", "<hc from='lead'>Done &amp;lt;</hc>"
	event, ok = agentEventFromHook("claude", h, env(nil))
	if !ok || event.Kind != "stop" || event.Title != "lead: Done &lt;" || !event.valid() {
		t.Fatalf("stop: %+v", event)
	}
}

func TestHcMessageStatusAndPreview(t *testing.T) {
	raw := "<hc from='t7 review' reach='later'>First\nSecond\nThird\nFourth\nFifth\nSixth\nSeventh</hc>"
	h := notifier.HookInfo{Event: "Notification", Session: "s", Kind: "permission_prompt", Message: raw}
	event, ok := agentEventFromHook("claude", h, env(nil))
	if !ok || event.Kind != "approval" || event.Title != "review (t7): First Second Third Fourth Fifth Sixth Seventh" {
		t.Fatalf("notification: %+v", event)
	}
	state, _, message, _ := hcRowState(hcTerminal{Status: map[string]any{"state": "blocked", "msg": raw}}, time.Now())
	if state != "question" || message != event.Title {
		t.Fatalf("status: %q %q", state, message)
	}
	preview := hcFormattedDisplay(raw)
	if got := e2ePreviewLines(preview); len(got) != e2eMaxLines || got[0] != "review (t7): First" {
		t.Fatalf("preview: %q", got)
	}
	if got := hcExcerpt(raw, 200, true); got != "review (t7): First\nSecond\nThird\nFourth\nFifth\nSixth" {
		t.Fatalf("excerpt: %q", got)
	}
}
