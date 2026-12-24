package main

import (
	"fmt"
	"sync"
)

func insertion(s []int64) {
	for i := 1; i < len(s); i++ {
		v := s[i]
		j := i
		for j > 0 && s[j-1] > v {
			s[j] = s[j-1]
			j--
		}
		s[j] = v
	}
}

func partition(s []int64) int {
	n := len(s)
	pivot := s[n-1]
	k := 0
	for i := 0; i < n-1; i++ {
		if s[i] < pivot {
			s[i], s[k] = s[k], s[i]
			k++
		}
	}
	s[n-1] = s[k]
	s[k] = pivot
	return k
}

func psort(s []int64) {
	if len(s) <= 32 {
		insertion(s)
		return
	}
	mid := partition(s)
	lo, hi := s[:mid], s[mid+1:]
	if len(lo)+len(hi) > 4096 {
		var wg sync.WaitGroup
		wg.Add(1)
		go func() { psort(hi); wg.Done() }()
		psort(lo)
		wg.Wait()
	} else {
		psort(lo)
		psort(hi)
	}
}

func main() {
	n := 5000000
	v := make([]int64, 0, n)
	x := int64(12345)
	for i := 0; i < n; i++ {
		x = (x*1103515245 + 12345) % 2147483648
		v = append(v, x)
	}
	psort(v)
	check := int64(0)
	for i := 0; i < n; i++ {
		if i > 0 && v[i-1] > v[i] {
			fmt.Println("unsorted")
			return
		}
		check = (check*31 + v[i]) % 1000000007
	}
	fmt.Println(check)
}
