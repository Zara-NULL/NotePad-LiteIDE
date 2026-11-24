// SPDX-License-Identifier: MIT
// NotePad-LiteIDE Rust 语法演示（七次审查 RAC-41）：生命周期、宏、match、trait。
use std::fmt;

pub struct Person<'a> {
    name: &'a str,
    age: u32,
}

impl<'a> fmt::Display for Person<'a> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} ({})", self.name, self.age)
    }
}

fn classify(code: i32) -> &'static str {
    match code {
        200 => "ok",
        404 => "not found",
        _ if code >= 500 => "server error",
        _ => "unknown",
    }
}

fn main() {
    let person = Person { name: "Ada", age: 36 };
    let values = vec![1, 2, 3];
    let total: i32 = values.iter().map(|v| v * 2).sum();
    println!("{} {} {}", person, classify(200), total);
}
