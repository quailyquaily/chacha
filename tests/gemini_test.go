package gemini

import (
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/quailyquaily/uniai/chat"
)

func TestChachaGemini(t *testing.T) {
	eff := chat.ReasoningEffortHigh
	choice := chat.ToolChoiceFunction("lookup")
	req := &chat.Request{Model: "gemini-3-flash", Messages: []chat.Message{chat.System("brief"), chat.User("hello")},
		Tools:      []chat.Tool{chat.FunctionTool("lookup", "desc", []byte("{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"integer\"}},\"additionalProperties\":false}"))},
		ToolChoice: &choice, Options: chat.Options{ReasoningEffort: &eff, ReasoningDetails: true}}
	dir := os.Getenv("CHACHA_FIXTURES")
	raw, err := os.ReadFile(filepath.Join(dir, "gemini.json"))
	if err != nil {
		t.Fatal(err)
	}
	var obj geminiResponse
	if err = json.Unmarshal(raw, &obj); err != nil {
		t.Fatal(err)
	}
	first, err := toChatResult(&obj, req.Model, true)
	if err != nil {
		t.Fatal(err)
	}
	f, err := os.Open(filepath.Join(dir, "gemini.sse"))
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	p, err := New(Config{APIKey: "local"})
	if err != nil {
		t.Fatal(err)
	}
	stream, err := p.chatStream(f, req.Model, true, func(chat.StreamEvent) error { return nil })
	if err != nil {
		t.Fatal(err)
	}
	for _, r := range []*chat.Result{first, stream} {
		if r.Text != "你好!" || r.Usage.OutputTokens != 5 || r.Usage.TotalTokens != 10 || len(r.ToolCalls) != 1 || r.ToolCalls[0].ID != "call_3|ts:c2ln" {
			t.Fatalf("result %+v", r)
		}
	}
	for _, file := range []string{"gemini", "gemini-replay", "gemini-count"} {
		if file == "gemini-replay" {
			req.Messages = append(req.Messages, chat.AssistantToolCalls(first.ToolCalls...), chat.ToolResult(first.ToolCalls[0].ID, "found"))
		}
		body, err := buildRequest(req, req.Model)
		if err != nil {
			t.Fatal(err)
		}
		expected, err := json.Marshal(body)
		if err != nil {
			t.Fatal(err)
		}
		data, err := os.ReadFile(filepath.Join(os.Getenv("CHACHA_NATIVE"), file))
		if err != nil {
			t.Fatal(err)
		}
		var want, got map[string]any
		if json.Unmarshal(expected, &want) != nil || json.Unmarshal(data, &got) != nil {
			t.Fatal("json")
		}
		if file == "gemini-count" {
			want["model"] = "models/" + req.Model
			want = map[string]any{"generateContentRequest": want}
		}
		if !reflect.DeepEqual(want, got) {
			t.Fatalf("Go %v C %v", want, got)
		}
	}
}
