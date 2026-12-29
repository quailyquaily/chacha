package openairesp

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/openai/openai-go/v3/responses"
	"github.com/quailyquaily/uniai/chat"
	"github.com/quailyquaily/uniai/jsonmap"
)

func TestChachaResponses(t *testing.T) {
	file, err := os.Open(os.Getenv("CHACHA_REQUESTS"))
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	dec := json.NewDecoder(file)
	max, eff, choice := 256, chat.ReasoningEffortHigh, chat.ToolChoiceFunction("lookup")
	req := &chat.Request{Model: "gpt-5.4", Messages: []chat.Message{chat.System("brief"), chat.User("hello"),
		chat.AssistantToolCalls(chat.ToolCall{ID: "old", Function: chat.ToolCallFunction{Name: "lookup", Arguments: "{}"}}),
		chat.ToolResult("old", "found")},
		Tools: []chat.Tool{chat.FunctionTool("lookup", "desc", []byte("{\"type\":\"object\",\"properties\":{}}"))}, ToolChoice: &choice,
		Options: chat.Options{MaxTokens: &max, ReasoningEffort: &eff, ReasoningDetails: true,
			OpenAI: jsonmap.JSONMap{"previous_response_id": "r0", "response_format": "json_object", "verbosity": "high"}}}
	params, err := buildParams(req, "", false)
	if err != nil {
		t.Fatal(err)
	}
	data, err := json.Marshal(params)
	if err != nil {
		t.Fatal(err)
	}
	var want, actual any
	if json.Unmarshal(data, &want) != nil || dec.Decode(&actual) != nil || !reflect.DeepEqual(actual, want) {
		t.Fatalf("C %v Go %s", actual, data)
	}
	if err := dec.Decode(&actual); err != nil {
		t.Fatal(err)
	}
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var payload any
		if r.URL.Path != "/responses/input_tokens" || json.NewDecoder(r.Body).Decode(&payload) != nil || !reflect.DeepEqual(payload, actual) {
			t.Errorf("count C %v Go %v", actual, payload)
		}
		w.Header().Set("Content-Type", "application/json")
		w.Write([]byte("{\"input_tokens\":42}"))
	}))
	defer server.Close()
	p, err := New(Config{APIKey: "local", BaseURL: server.URL})
	if err != nil {
		t.Fatal(err)
	}
	if count, err := p.CountTokens(t.Context(), req); err != nil || count.InputTokens != 42 {
		t.Fatalf("count %v %v", count, err)
	}
	dir := os.Getenv("CHACHA_FIXTURES")
	raw, err := os.ReadFile(filepath.Join(dir, "response.json"))
	if err != nil {
		t.Fatal(err)
	}
	var obj responses.Response
	if err = json.Unmarshal(raw, &obj); err != nil {
		t.Fatal(err)
	}
	stream, err := os.Open(filepath.Join(dir, "response.sse"))
	if err != nil {
		t.Fatal(err)
	}
	defer stream.Close()
	result, err := streamChatFromResponse(&http.Response{Body: stream, Header: http.Header{"Content-Type": {"text/event-stream"}}}, true)
	if err != nil {
		t.Fatal(err)
	}
	for _, r := range []*chat.Result{toResult(&obj), result} {
		if r.Text != "你好!" || r.ID != "resp_1" || r.Usage.TotalTokens != 10 || r.Usage.Cache.CachedInputTokens != 2 || len(r.ToolCalls) != 1 || r.ToolCalls[0].ID != "call_1" || r.Reasoning == nil || !reflect.DeepEqual(r.Reasoning.Summary, []string{"plan"}) {
			t.Fatalf("result %+v", r)
		}
	}
}
