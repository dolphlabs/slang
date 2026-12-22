package main

import (
	"bytes"
	"encoding/csv"
	"fmt"
	"io"
	"os"
	"sort"
	"time"
)

func main() {
	data, _ := os.ReadFile("data/data.csv")
	var ms []float64
	for i := 0; i < 7; i++ {
		t0 := time.Now()
		r := csv.NewReader(bytes.NewReader(data))
		n := 0
		for {
			rec, err := r.Read()
			if err == io.EOF {
				break
			}
			n += len(rec)
		}
		ms = append(ms, float64(time.Since(t0).Microseconds())/1000)
		if i == 0 {
			fmt.Println("fields", n)
		}
	}
	fmt.Println("go encoding/csv ms", ms)
	sort.Float64s(ms)
	fmt.Println("median", ms[3])
}
