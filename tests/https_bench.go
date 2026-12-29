package main

import (
	"context"
	"fmt"
	"os"
	"syscall"
	"time"

	"github.com/quailyquaily/uniai"
)

func cpu() int64 {
	var usage syscall.Rusage
	if err := syscall.Getrusage(syscall.RUSAGE_SELF, &usage); err != nil {
		panic(err)
	}
	return (usage.Utime.Sec+usage.Stime.Sec)*1000000 + usage.Utime.Usec + usage.Stime.Usec
}

func main() {
	client := uniai.New(uniai.Config{Provider: "openai", OpenAIAPIBase: os.Args[1], OpenAIAPIKey: "local"})
	for i := 0; i < 55; i++ {
		var first int64
		count := 0
		start, used := time.Now(), cpu()
		r, err := client.Chat(context.Background(), uniai.WithModel("demo"), uniai.WithMessages(uniai.User("hello")),
			uniai.WithOnStream(func(event uniai.StreamEvent) error {
				if event.Delta != "" {
					if count == 0 {
						first = time.Since(start).Microseconds()
					}
					count++
				}
				return nil
			}))
		if err != nil {
			panic(err)
		}
		if len(r.Text) != 608 || count != 128 {
			panic("invalid sample")
		}
		if i >= 5 {
			fmt.Println(first, time.Since(start).Microseconds(), cpu()-used)
		}
	}
}
