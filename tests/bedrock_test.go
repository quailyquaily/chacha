package bedrock

import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"reflect"
	"testing"
	"time"

	"github.com/aws/aws-sdk-go-v2/aws"
	"github.com/aws/aws-sdk-go-v2/aws/signer/v4"
	"github.com/quailyquaily/uniai/chat"
)

func TestChachaBedrock(t *testing.T) {
	eff := chat.ReasoningEffortHigh
	req := &chat.Request{Messages: []chat.Message{chat.System("brief"), chat.UserParts(chat.WithPartCacheControl(chat.TextPart("hello"), chat.CacheTTL5m()))}, Options: chat.Options{ReasoningDetails: true, ReasoningEffort: &eff}}
	expected, err := buildRequest(req, "us.anthropic.claude-sonnet-4-6-v1:0", false)
	if err != nil {
		t.Fatal(err)
	}
	for _, file := range []string{"bedrock", "bedrock-count", "bedrock-stream"} {
		wire, err := os.ReadFile(filepath.Join(os.Getenv("CHACHA_NATIVE"), file))
		if err != nil {
			t.Fatal(err)
		}
		r, err := http.ReadRequest(bufio.NewReader(bytes.NewReader(wire)))
		if err != nil {
			t.Fatal(err)
		}
		payload, err := io.ReadAll(r.Body)
		r.Body.Close()
		if err != nil {
			t.Fatal(err)
		}
		hash := sha256.Sum256(payload)
		stamp, err := time.Parse("20060102T150405Z", r.Header.Get("X-Amz-Date"))
		if err != nil {
			t.Fatal(err)
		}
		ref, err := http.NewRequest("POST", "https://"+r.Host+r.RequestURI, nil)
		if err != nil {
			t.Fatal(err)
		}
		ref.Header.Set("Content-Type", "application/json")
		cred := aws.Credentials{AccessKeyID: "EXAMPLE", SecretAccessKey: "local-secret", SessionToken: "local-session"}
		if err = v4.NewSigner().SignHTTP(t.Context(), cred, ref, hex.EncodeToString(hash[:]), "bedrock", "us-east-1", stamp); err != nil {
			t.Fatal(err)
		}
		if r.Header.Get("Authorization") != ref.Header.Get("Authorization") {
			t.Fatalf("SigV4 mismatch on %s: %s / %s", file, r.Header.Get("Authorization"), ref.Header.Get("Authorization"))
		}
		if file == "bedrock-count" {
			var env struct {
				Input struct{ InvokeModel struct{ Body string } }
			}
			if err = json.Unmarshal(payload, &env); err != nil {
				t.Fatal(err)
			}
			payload, err = base64.StdEncoding.DecodeString(env.Input.InvokeModel.Body)
			if err != nil {
				t.Fatal(err)
			}
		}
		var want, got any
		if json.Unmarshal(expected, &want) != nil || json.Unmarshal(payload, &got) != nil || !reflect.DeepEqual(want, got) {
			t.Fatalf("Go %s C %s", expected, payload)
		}
	}
}
