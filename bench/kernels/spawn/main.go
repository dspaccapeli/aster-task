package main

import (
	"fmt"
	"sync"
)

// Spawns 100k goroutines in batches of 1,000 and waits for them.
func main() {
	total := int64(0)
	for batch := 0; batch < 100; batch++ {
		results := make([]int32, 1000)
		var wg sync.WaitGroup
		for i := 0; i < 1000; i++ {
			n := batch*1000 + i
			wg.Add(1)
			go func() {
				defer wg.Done()
				results[i] = int32(n % 7)
			}()
		}
		wg.Wait()
		for _, r := range results {
			total += int64(r)
		}
	}
	fmt.Println(total)
}
