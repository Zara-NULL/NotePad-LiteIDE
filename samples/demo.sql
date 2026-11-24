-- SPDX-License-Identifier: MIT
-- NotePad-LiteIDE SQL 语法演示（七次审查 RAC-42）
CREATE TABLE IF NOT EXISTS persons (
    id INTEGER PRIMARY KEY,
    name TEXT NOT NULL,
    age INTEGER DEFAULT 0
);

INSERT INTO persons (name, age) VALUES ('Ada', 36), ('Grace', 85);

SELECT name, age
FROM persons
WHERE age >= 30
ORDER BY age DESC
LIMIT 10;
