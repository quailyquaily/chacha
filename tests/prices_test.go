package uniai

import (
	"bufio"
	"fmt"
	"math"
	"os"
	"testing"
)

func TestChachaPricing(t *testing.T) {
	f, err := os.Open(os.Getenv("CHACHA_PRICES"))
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	catalog := DefaultPricingCatalog()
	scan := bufio.NewScanner(f)
	count := 0
	for scan.Scan() {
		var provider, model, currency string
		var u Usage
		var got float64
		if _, err := fmt.Sscan(scan.Text(), &provider, &model, &u.InputTokens, &u.Cache.CachedInputTokens, &u.Cache.CacheCreationInputTokens, &currency, &got); err != nil {
			t.Fatal(err)
		}
		u.OutputTokens = 37
		want, ok := catalog.EstimateChatCostWithInferenceProvider(provider, model, u)
		if ok != (currency != "-") || (ok && (currency != want.Currency || math.Abs(got-want.Total) > 1e-10)) {
			t.Fatalf("%s: %+v", scan.Text(), want)
		}
		count++
	}
	if scan.Err() != nil || count == 0 {
		t.Fatal("missing pricing rows")
	}
	t.Logf("%d price comparisons", count)
}
