package anthropic

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/quailyquaily/uniai/chat"
	"github.com/quailyquaily/uniai/jsonmap"
)

func TestChachaAnthropic(t *testing.T) {
	f, err := os.Open(os.Getenv("CHACHA_REQUESTS"))
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	dec := json.NewDecoder(f)
	var actual any
	for i := 0; i < 3; i++ {
		if err := dec.Decode(&actual); err != nil {
			t.Fatal(err)
		}
	}
	dir := os.Getenv("CHACHA_FIXTURES")
	data, err := os.ReadFile(filepath.Join(dir, "anthropic.json"))
	if err != nil {
		t.Fatal(err)
	}
	var obj anthropicResponse
	if err = json.Unmarshal(data, &obj); err != nil {
		t.Fatal(err)
	}
	first, err := toResult(&obj, true)
	if err != nil {
		t.Fatal(err)
	}
	stream, err := os.Open(filepath.Join(dir, "anthropic.sse"))
	if err != nil {
		t.Fatal(err)
	}
	defer stream.Close()
	p := New(Config{APIKey: "local"})
	second, err := p.chatStream(stream, true, func(chat.StreamEvent) error { return nil })
	if err != nil {
		t.Fatal(err)
	}
	for _, r := range []*chat.Result{first, second} {
		if r.ID != "msg_1" || r.Text != "你好!" || r.Usage.TotalTokens != 10 || r.Usage.InputTokens != 6 || len(r.ToolCalls) != 1 || r.ToolCalls[0].ID != "t1" || len(r.Messages) != 1 {
			t.Fatalf("result %+v", r)
		}
	}
	eff := chat.ReasoningEffortHigh
	choice := chat.ToolChoice{Mode: "auto"}
	req := &chat.Request{Model: "claude-sonnet-4-6", Messages: []chat.Message{chat.System("brief"), chat.User("hello")},
		Tools: []chat.Tool{chat.FunctionTool("lookup", "desc", nil)}, ToolChoice: &choice,
		Options: chat.Options{ReasoningEffort: &eff, ReasoningDetails: true, Anthropic: jsonmap.JSONMap{"disable_parallel_tool_use": true, "top_k": 5}}}
	for _, streaming := range []bool{false, true} {
		if streaming {
			part := chat.WithPartCacheControl(chat.TextPart("found"), chat.CacheControl{})
			req.Messages = append(req.Messages, second.Messages[0], chat.Message{Role: chat.RoleTool, ToolCallID: "t1", Parts: []chat.Part{part}})
		}
		body, err := buildRequest(req, req.Model)
		if err != nil {
			t.Fatal(err)
		}
		body.Stream = streaming
		data, err := json.Marshal(body)
		if err != nil {
			t.Fatal(err)
		}
		var want any
		if dec.Decode(&actual) != nil || json.Unmarshal(data, &want) != nil || !reflect.DeepEqual(actual, want) {
			t.Fatalf("C %v Go %s", actual, data)
		}
	}
	if err := dec.Decode(&actual); err != nil {
		t.Fatal(err)
	}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var payload any
		if r.URL.Path != "/v1/messages/count_tokens" || r.Header.Get("x-api-key") != "local" || json.NewDecoder(r.Body).Decode(&payload) != nil || !reflect.DeepEqual(actual, payload) {
			t.Errorf("Go %v C %v", payload, actual)
		}
		w.Header().Set("Content-Type", "application/json")
		w.Write([]byte("{\"input_tokens\":6}"))
	}))
	defer srv.Close()
	counter := New(Config{APIKey: "local", APIBase: srv.URL + "/v1"})
	count, err := counter.CountTokens(t.Context(), req)
	if err != nil || count.InputTokens != 6 {
		t.Fatalf("count %v %v", count, err)
	}
}
