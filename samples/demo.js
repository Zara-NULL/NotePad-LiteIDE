// SPDX-License-Identifier: MIT
// NotePad-LiteIDE JavaScript 语法演示（七次审查 RAC-41）：函数、模板串、类、可选链。
class Greeter {
  constructor(name, age) {
    this.name = name;
    this.age = age;
  }

  display() {
    return `${this.name} (${this.age})`;
  }
}

function count(items, limit = 10) {
  let total = 0;
  for (const item of items) {
    if (item != null) total += 1;
  }
  return Math.min(total, limit ?? 10);
}

const person = new Greeter("Ada", 36);
const raw = `模板字符串 ${person?.name ?? "none"}`;
console.log(raw, count([1, 2, 3]));
