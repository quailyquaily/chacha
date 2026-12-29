package openai

import (
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"github.com/quailyquaily/uniai/chat"
)

func TestChachaMapping(t *testing.T) {
	read := func(path string) []string {
		data, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		return strings.Split(strings.TrimSpace(string(data)), "\n")
	}
	cases := read(filepath.Join(os.Getenv("CHACHA_FIXTURES"), "models.txt"))
	actual := read(os.Getenv("CHACHA_ACTUAL"))
	if len(cases) != len(actual) {
		t.Fatal(len(cases), len(actual))
	}
	for i, row := range cases {
		parts := strings.SplitN(row, " ", 3)
		temp, top, pen, maxTokens := 0.0, 0.8, 0.2, 256
		effort := chat.ReasoningEffortHigh
		req := &chat.Request{Model: parts[1], Messages: []chat.Message{chat.User("hello")},
			Options: chat.Options{Temperature: &temp, TopP: &top, PresencePenalty: &pen, FrequencyPenalty: &pen, MaxTokens: &maxTokens, ReasoningEffort: &effort}}
		if err := json.Unmarshal([]byte(parts[2]), &req.Options.OpenAI); err != nil {
			t.Fatal(err)
		}
		params, err := buildChatParams(req, "", chatRoute{officialAPI: parts[0] == "openai", ark: parts[0] == "ark"})
		if err != nil {
			if actual[i] != "ERROR" {
				t.Errorf("%s want error %v got %s", row, err, actual[i])
			}
			continue
		}
		payload, err := json.Marshal(params)
		if err != nil {
			t.Fatal(err)
		}
		var a, b any
		if json.Unmarshal(payload, &a) != nil || json.Unmarshal([]byte(actual[i]), &b) != nil || !reflect.DeepEqual(a, b) {
			t.Errorf("%s\nGo %s\nC  %s", row, payload, actual[i])
		}
	}
}
