// SPDX-License-Identifier: MIT
// NotePad-LiteIDE TypeScript 语法演示（七次审查 RAC-41）：接口、泛型、模板串、装饰器。
interface Person {
  name: string;
  age: number;
}

class Greeter implements Person {
  constructor(public name: string, public age: number) {}

  display(): string {
    return `${this.name} (${this.age})`;
  }
}

function count<T>(items: T[], limit: number = 10): number {
  let total = 0;
  for (const item of items) {
    if (item) total += 1;
  }
  return Math.min(total, limit);
}

const people: Person[] = [new Greeter("Ada", 36)];
const raw = `模板字符串 ${people.length} 项`;
console.log(raw, count(people));
