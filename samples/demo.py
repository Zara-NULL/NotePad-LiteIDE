# SPDX-License-Identifier: MIT
# NotePad-LiteIDE Python 语法演示（七次审查 RAC-42）：三引号、f-string、装饰器、async。
"""模块级文档字符串，演示多行字符串与中文内容。"""
import asyncio
from dataclasses import dataclass


@dataclass
class Person:
    name: str
    age: int = 0

    def display(self) -> str:
        return f"{self.name} ({self.age})"


async def count_values(values: list[int], limit: int = 10) -> int:
    total = 0
    for value in values:
        if not isinstance(value, int):
            continue
        total += value
    await asyncio.sleep(0)
    return min(total, limit)


def main() -> None:
    person = Person("Ada", 36)
    text = r"C:\Users\demo\raw-path"
    multi = """第一行
第二行"""
    print(person.display(), text, multi, count_values)


if __name__ == "__main__":
    main()
