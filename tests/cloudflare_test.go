package cloudflare

import (
	"encoding/json"
	"github.com/quailyquaily/uniai/chat"
	"os"
	"path/filepath"
	"reflect"
	"testing"
)

func TestChachaCloudflare(t *testing.T) {
	choice := chat.ToolChoiceFunction("lookup")
	req := &chat.Request{Messages: []chat.Message{chat.System("brief"), chat.User("hello"),
		chat.AssistantToolCalls(chat.ToolCall{ID: "old", Function: chat.ToolCallFunction{Name: "lookup", Arguments: "{\"x\":1}"}}), chat.ToolResult("old", "found")},
		Tools:      []chat.Tool{chat.FunctionTool("lookup", "desc", []byte("{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"integer\"}},\"additionalProperties\":false}"))},
		ToolChoice: &choice}
	for file, model := range map[string]string{"cloudflare": "@cf/example", "cloudflare-oss": "@cf/openai/gpt-oss-20b"} {
		body, err := buildPayload(req, model)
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
		var want, got any
		if json.Unmarshal(expected, &want) != nil || json.Unmarshal(data, &got) != nil || !reflect.DeepEqual(want, got) {
			t.Fatalf("Go %s C %s", expected, data)
		}
	}
	data, err := os.ReadFile(filepath.Join(os.Getenv("CHACHA_FIXTURES"), "cloudflare.json"))
	if err != nil {
		t.Fatal(err)
	}
	var envelope struct{ Result json.RawMessage }
	if err = json.Unmarshal(data, &envelope); err != nil {
		t.Fatal(err)
	}
	r := toChatResult(envelope.Result, "@cf/example")
	if r.Text != "你好!" || r.Usage.TotalTokens != 10 || r.FinishReason != "stop" {
		t.Fatalf("result %+v", r)
	}
}
