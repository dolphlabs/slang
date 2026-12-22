package main

import (
	"bytes"
	"fmt"
	"html/template"
	"strconv"
	"time"
)

type Row struct {
	ID                        int
	Name, Email, City, Amount string
}

func main() {
	src := `<html><head><title>{{ .Title }}</title></head><body><h1>{{ .Title }}</h1><table>{{ range .Rows }}<tr><td>{{ .ID }}</td><td><a href="/users/{{ .ID }}">{{ .Name }}</a></td><td><a href="mailto:{{ .Email }}">{{ .Email }}</a></td><td>{{ .City }}</td><td>{{ .Amount }}</td><td><a href="/orders?user={{ .Name }}">orders</a></td></tr>{{ end }}</table></body></html>`
	t := template.Must(template.New("page").Parse(src))
	var rows []Row
	for i := 0; i < 100; i++ {
		rows = append(rows, Row{i, "User <" + strconv.Itoa(i) + "> & co", "user" + strconv.Itoa(i) + "@example.com",
			"City \"" + strconv.Itoa(i%7) + "\"", strconv.Itoa(i*37%1000) + ".50"})
	}
	page := struct {
		Title string
		Rows  []Row
	}{"Orders & Users", rows}
	var b bytes.Buffer
	t.Execute(&b, page)
	fmt.Println("bytes", b.Len())
	n := 2000
	for r := 0; r < 5; r++ {
		t0 := time.Now()
		for i := 0; i < n; i++ {
			b.Reset()
			t.Execute(&b, page)
		}
		fmt.Println("go render us", time.Since(t0).Microseconds()/int64(n))
	}
}
