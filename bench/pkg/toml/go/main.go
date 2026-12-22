package main

import (
	"fmt"
	"os"
	"sort"
	"time"

	"github.com/BurntSushi/toml"
)

func main() {
	data, _ := os.ReadFile("data/doc.toml")
	var ms []float64
	for i := 0; i < 7; i++ {
		t0 := time.Now()
		var v map[string]any
		if _, err := toml.Decode(string(data), &v); err != nil {
			panic(err)
		}
		ms = append(ms, float64(time.Since(t0).Microseconds())/1000)
	}
	fmt.Println("go BurntSushi/toml ms", ms)
	sort.Float64s(ms)
	fmt.Println("median", ms[3])
}
