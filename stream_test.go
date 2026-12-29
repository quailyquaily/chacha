package oaicompat

import (
	"bytes"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"strings"
	"testing"

	openai "github.com/openai/openai-go/v3"
	"github.com/quailyquaily/uniai/chat"
)

func textOnly(input []byte) (string, error) {
	var out strings.Builder
	for line := range bytes.Lines(input) {
		data, ok := bytes.CutPrefix(line, []byte("data: "))
		if !ok {
			continue
		}
		data = bytes.TrimSpace(data)
		if bytes.Equal(data, []byte("[DONE]")) {
			return out.String(), nil
		}
		var chunk struct {
			Choices []struct {
				Delta struct {
					Content string `json:"content"`
				} `json:"delta"`
			} `json:"choices"`
		}
		if err := json.Unmarshal(data, &chunk); err != nil {
			return "", err
		}
		if len(chunk.Choices) > 0 {
			out.WriteString(chunk.Choices[0].Delta.Content)
		}
	}
	return "", io.ErrUnexpectedEOF
}

func BenchmarkChacha(b *testing.B) {
	input, err := os.ReadFile(os.Getenv("SSE_FILE"))
	if err != nil {
		b.Fatal(err)
	}
	want, err := os.ReadFile(os.Getenv("SSE_FILE") + ".txt")
	if err != nil {
		b.Fatal(err)
	}
	for _, tc := range []struct {
		name string
		run  func([]byte) (string, error)
	}{
		{"TextOnly", textOnly},
		{"Uniai", func(data []byte) (string, error) {
			resp := &http.Response{Body: io.NopCloser(bytes.NewReader(data)), Header: http.Header{"Content-Type": {"text/event-stream"}}}
			result, err := ChatStreamFromResponse(resp, false, nil)
			if err != nil {
				return "", err
			}
			return result.Text, nil
		}},
	} {
		b.Run(tc.name, func(b *testing.B) {
			b.SetBytes(int64(len(input)))
			expected := string(want)
			for b.Loop() {
				got, err := tc.run(input)
				if err != nil || got != expected {
					b.Fatalf("text length %d, want %d, err %v", len(got), len(expected), err)
				}
			}
		})
	}
}

func BenchmarkSDK(b *testing.B) {
	data, err := os.ReadFile(os.Getenv("SSE_FILE"))
	if err != nil {
		b.Fatal(err)
	}
	expected, err := os.ReadFile(os.Getenv("SSE_FILE") + ".txt")
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(data)))
	for b.Loop() {
		resp := &http.Response{Body: io.NopCloser(bytes.NewReader(data)), Header: http.Header{"Content-Type": {"text/event-stream"}}}
		count := 0
		done := false
		result, err := ChatStreamFromResponse(resp, false, func(e chat.StreamEvent) error {
			if e.Done {
				done = e.FinishReason == "stop"
			} else {
				count++
			}
			return nil
		})
		if err != nil || !done || count != 128 || result.Text != string(expected) || len(result.Raw.([]openai.ChatCompletionChunk)) != 129 {
			b.Fatal("unexpected stream result", err)
		}
	}
}
