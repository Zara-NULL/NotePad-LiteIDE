// SPDX-License-Identifier: MIT
// NotePad-LiteIDE Go 语法演示（七次审查 RAC-42）：关键字、反引号原始串、结构体。
package main

import (
	"fmt"
	"strings"
)

type Person struct {
	Name string
	Age  int
}

func (p Person) Display() string {
	return fmt.Sprintf("%s (%d)", p.Name, p.Age)
}

func main() {
	person := Person{Name: "Ada", Age: 36}
	raw := `原始字符串 raw \n 不转义 ${not interpolated}`
	var total int
	for i := 0; i < 3; i++ {
		total += i
	}
	fmt.Println(strings.ToUpper(person.Display()), raw, total)
}
