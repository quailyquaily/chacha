package azure

import (
	"encoding/json"
	"github.com/quailyquaily/uniai/chat"
	"github.com/quailyquaily/uniai/jsonmap"
	"net/http"
	"net/http/httptest"
	"os"
	"reflect"
	"testing"
)

func TestChachaAzure(t *testing.T) {
	file, err := os.Open(os.Getenv("CHACHA_REQUESTS"))
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	dec := json.NewDecoder(file)
	var actual any
	for i := 0; i < 3; i++ {
		if err := dec.Decode(&actual); err != nil {
			t.Fatal(err)
		}
	}
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var payload any
		if r.URL.RequestURI() != "/openai/deployments/dep/chat/completions?api-version=2024-08-01-preview" || r.Header.Get("api-key") != "local" || json.NewDecoder(r.Body).Decode(&payload) != nil || !reflect.DeepEqual(payload, actual) {
			t.Errorf("URL %s C %v Go %v", r.URL, actual, payload)
		}
		w.Header().Set("Content-Type", "application/json")
		w.Write([]byte("{\"choices\":[{\"message\":{\"content\":\"OK\"},\"finish_reason\":\"stop\"}]}"))
	}))
	defer server.Close()
	p, err := New(Config{Endpoint: server.URL, APIKey: "local", Deployment: "dep"})
	if err != nil {
		t.Fatal(err)
	}
	max := 256
	r, err := p.Chat(t.Context(), &chat.Request{Model: "ignored", Messages: []chat.Message{chat.User("hello"),
		chat.AssistantToolCalls(chat.ToolCall{ID: "old", Function: chat.ToolCallFunction{Name: "lookup", Arguments: "{}"}}), chat.ToolResult("old", "found")}, Options: chat.Options{MaxTokens: &max, OpenAI: jsonmap.JSONMap{"store": true}, Azure: jsonmap.JSONMap{"seed": 7}}})
	if err != nil || r.Text != "OK" {
		t.Fatalf("%v %v", r, err)
	}
}
