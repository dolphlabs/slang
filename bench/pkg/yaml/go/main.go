package main

import (
	"fmt"
	"os"
	"sort"
	"time"

	"gopkg.in/yaml.v3"
)

func main() {
	data, _ := os.ReadFile("data/doc.yaml")
	var ms []float64
	for i := 0; i < 7; i++ {
		t0 := time.Now()
		var v any
		if err := yaml.Unmarshal(data, &v); err != nil {
			panic(err)
		}
		ms = append(ms, float64(time.Since(t0).Microseconds())/1000)
	}
	fmt.Println("go yaml.v3 ms", ms)
	sort.Float64s(ms)
	fmt.Println("median", ms[3])
}
