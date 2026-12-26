// Go with cgo: goroutines call in while Go's own signals and garbage
// collector run.
package main

/*
#include "pricing.h"
#include <stdlib.h>
*/
import "C"

import (
	"errors"
	"fmt"
	"os"
	"runtime"
	"strings"
	"sync"
	"unsafe"
)

func quote(sku string, qty int) (int, error) {
	s := C.CString(sku)
	defer C.free(unsafe.Pointer(s))
	var out C.int64_t
	var e *C.char
	if C.price_quote(s, C.int64_t(qty), &out, &e) != 0 {
		defer C.pricing_free(unsafe.Pointer(e))
		return 0, errors.New(C.GoString(e))
	}
	return int(out), nil
}

func main() {
	fail := func(what ...any) { fmt.Println(what...); os.Exit(1) }
	if _, err := quote("boom", 1); err == nil || !strings.Contains(err.Error(), "no such sku: boom") {
		fail("panic:", err)
	}
	var wg sync.WaitGroup
	for g := 0; g < 32; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 1; i < 500; i++ {
				if n, err := quote("a", i); err != nil || n != i*1999 {
					fail(n, err)
				}
				if i%100 == 0 {
					runtime.GC()
				}
			}
			if C.price_parallel(4) != 14 || C.price_deep(50000) != 50001 {
				fail("parallel or deep")
			}
		}()
	}
	wg.Wait()
	C.pricing_stop()
	fmt.Println("ok")
}
