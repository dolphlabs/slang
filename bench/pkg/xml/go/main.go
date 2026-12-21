package main

import (
	"bytes"
	"encoding/xml"
	"fmt"
	"os"
	"sort"
	"time"
)

type Node struct {
	Name     string
	Attrs    []xml.Attr
	Children []*Node
	Text     string
}

func parse(data []byte) *Node {
	d := xml.NewDecoder(bytes.NewReader(data))
	root := &Node{}
	stack := []*Node{root}
	for {
		tok, err := d.Token()
		if err != nil {
			break
		}
		top := stack[len(stack)-1]
		switch t := tok.(type) {
		case xml.StartElement:
			n := &Node{Name: t.Name.Local, Attrs: t.Copy().Attr}
			top.Children = append(top.Children, n)
			stack = append(stack, n)
		case xml.EndElement:
			stack = stack[:len(stack)-1]
		case xml.CharData:
			top.Text += string(t)
		}
	}
	return root
}

func main() {
	data, _ := os.ReadFile("data/feed.xml")
	var ms []float64
	for i := 0; i < 7; i++ {
		t0 := time.Now()
		r := parse(data)
		ms = append(ms, float64(time.Since(t0).Microseconds())/1000)
		_ = r
	}
	fmt.Println("go encoding/xml ms", ms)
	sort.Float64s(ms)
	fmt.Println("median", ms[3])
}
