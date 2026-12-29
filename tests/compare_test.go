package oaicompat

import (
	"encoding/json"
	"net/http"
	"os"
	"path/filepath"
	"testing"

	openai "github.com/openai/openai-go/v3"
	"github.com/quailyquaily/uniai/chat"
)

func TestChachaFixture(t *testing.T) {
	dir := os.Getenv("CHACHA_FIXTURES")
	data, err := os.ReadFile(filepath.Join(dir, "chat.json"))
	if err != nil {
		t.Fatal(err)
	}
	var raw openai.ChatCompletion
	if err = json.Unmarshal(data, &raw); err != nil {
		t.Fatal(err)
	}
	plain := ChatCompletionToResult(&raw)
	body, err := os.Open(filepath.Join(dir, "chat.sse"))
	if err != nil {
		t.Fatal(err)
	}
	defer body.Close()
	resp := &http.Response{Header: http.Header{"Content-Type": {"text/event-stream"}}, Body: body}
	events := []chat.StreamEvent{}
	stream, err := ChatStreamFromResponse(resp, false, func(ev chat.StreamEvent) error {
		events = append(events, ev)
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	for _, r := range []*chat.Result{plain, stream} {
		if r.Text != "你好!" || r.FinishReason != "stop" || r.Usage.InputTokens != 8 || r.Usage.OutputTokens != 2 || r.Usage.TotalTokens != 10 {
			t.Fatalf("unexpected result: %+v", r)
		}
	}
	if len(events) != 3 || events[0].Delta != "你" || events[1].Delta != "好!" || !events[2].Done || events[2].Usage.TotalTokens != 10 {
		t.Fatalf("events: %+v", events)
	}
}

func TestChachaTools(t *testing.T) {
	body, err := os.Open(filepath.Join(os.Getenv("CHACHA_FIXTURES"), "tools.sse"))
	if err != nil {
		t.Fatal(err)
	}
	defer body.Close()
	resp := &http.Response{Header: http.Header{"Content-Type": {"text/event-stream"}}, Body: body}
	var text, reason, name string
	r, err := ChatStreamFromResponse(resp, true, func(e chat.StreamEvent) error {
		text += e.Delta
		if e.ReasoningDelta != nil {
			reason += e.ReasoningDelta.Delta
		}
		if e.ToolCallDelta != nil {
			name += e.ToolCallDelta.Name
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if text != "A" || reason != "think" || name != "get_time" || r.Text != "AB" || len(r.Choices) != 2 ||
		r.Choices[0].Message.EncryptedContent != "new" || r.Choices[1].Message.ReasoningContent != "other" ||
		r.ToolCalls[0].Function.Arguments != `{"x":1}` || r.Usage.Cache.CachedInputTokens != 20 ||
		r.Usage.Cache.CacheCreationInputTokens != 10 {
		t.Fatalf("%s %s %s %+v", text, reason, name, r)
	}
}
