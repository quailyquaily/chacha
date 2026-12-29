package uniai

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"math"
	"net/http"
	"os"
	"reflect"
	"testing"

	"github.com/quailyquaily/uniai/audio"
	"github.com/quailyquaily/uniai/evaluate"
	"github.com/quailyquaily/uniai/image"
	gem "github.com/quailyquaily/uniai/providers/gemini_decisions"
	oa "github.com/quailyquaily/uniai/providers/openai_decisions"
	"github.com/quailyquaily/uniai/providers/typesafe"
)

type chachaDecisionTransport struct {
	t           *testing.T
	Path        string
	Wire, Reply json.RawMessage
}

func (tr chachaDecisionTransport) RoundTrip(req *http.Request) (*http.Response, error) {
	defer req.Body.Close()
	var got, want any
	if req.URL.Path != tr.Path || json.NewDecoder(req.Body).Decode(&got) != nil ||
		json.Unmarshal(tr.Wire, &want) != nil || !reflect.DeepEqual(got, want) {
		tr.t.Fatalf("Go %s %v, C %s %v", req.URL.Path, got, tr.Path, want)
	}
	return &http.Response{StatusCode: 200, Body: io.NopCloser(bytes.NewReader(tr.Reply))}, nil
}

func TestChachaDecisions(t *testing.T) {
	f, err := os.Open(os.Getenv("CHACHA_SERVICES"))
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	scan := bufio.NewScanner(f)
	count := 0
	for scan.Scan() {
		var row struct {
			chachaDecisionTransport
			Provider, Model string
			Input           evaluate.Request
			Answers         map[string]evaluate.Answer
		}
		if err = json.Unmarshal(scan.Bytes(), &row); err != nil {
			t.Fatal(err)
		}
		row.t = t
		client := &http.Client{Transport: row.chachaDecisionTransport}
		var p interface {
			Evaluate(context.Context, *evaluate.Request) (*evaluate.Result, error)
		}
		switch row.Provider {
		case "openai":
			p, err = oa.New(oa.Config{APIKey: "local", HTTPClient: client})
		case "gemini":
			p, err = gem.New(gem.Config{APIKey: "local", HTTPClient: client})
		case "typesafe":
			p, err = typesafe.New(typesafe.Config{APIKey: "local", HTTPClient: client})
		default:
			t.Fatal(row.Provider)
		}
		if err != nil {
			t.Fatal(err)
		}
		row.Input.Model, row.Input.Provider = row.Model, row.Provider
		result, err := p.Evaluate(context.Background(), &row.Input)
		if err != nil {
			t.Fatal(err)
		}
		if !reflect.DeepEqual(row.Answers, result.Answers) {
			t.Fatalf("Go %+v C %+v", result.Answers, row.Answers)
		}
		count++
	}
	if scan.Err() != nil || count != 4 {
		t.Fatalf("read %d rows, %v", count, scan.Err())
	}
	t.Logf("%d native Evaluate comparisons", count)
}

func TestChachaServicePrices(t *testing.T) {
	f, err := os.Open(os.Getenv("CHACHA_SERVICES") + ".prices")
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	scan := bufio.NewScanner(f)
	catalog := DefaultPricingCatalog()
	count := 0
	for scan.Scan() {
		var kind, provider, model, currency string
		var text, media, ct, cm, to, mo int
		var got float64
		if _, err = fmt.Sscan(scan.Text(), &kind, &provider, &model, &text, &media, &ct, &cm, &to, &mo, &currency, &got); err != nil {
			t.Fatal(err)
		}
		var want *UsageCost
		var ok bool
		switch kind {
		case "evaluate":
			want, ok = catalog.EstimateEvaluateCost(provider, model, evaluate.Usage{InputTokens: &text, OutputTokens: &to})
		case "image":
			want, ok = catalog.EstimateImageCostWithInferenceProvider(provider, model, image.CreateImageUsage{InputTokens: text + media, InputTextTokens: text, InputImageTokens: media, CachedTextTokens: ct, CachedImageTokens: cm, OutputTokens: to + mo, OutputTextTokens: to, OutputImageTokens: mo})
		default:
			u := audio.Usage{Type: "tokens", InputTokens: text + media, InputTextTokens: text, InputAudioTokens: media, CachedTextTokens: ct, CachedAudioTokens: cm, OutputTokens: to + mo, OutputTextTokens: to, OutputAudioTokens: mo}
			if kind == "duration" {
				u.Type = kind
				u.Seconds = 12.5
			}
			if kind == "characters" {
				u.Type = kind
				u.Characters = 117
			}
			want, ok = catalog.EstimateAudioCostWithInferenceProvider(provider, model, u)
		}
		if !ok || math.Abs(want.Total-got) > 1e-11 || want.Currency != currency {
			t.Fatalf("%s Go %+v", scan.Text(), want)
		}
		count++
	}
	if scan.Err() != nil || count == 0 {
		t.Fatalf("price rows %d %v", count, scan.Err())
	}
	t.Logf("%d M4 price comparisons", count)
}
