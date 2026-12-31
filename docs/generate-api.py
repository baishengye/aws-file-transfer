#!/usr/bin/env python3
"""把本项目公开入口的中文文档注释生成为 Markdown，无第三方运行依赖。"""
import argparse
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HAR = ROOT / "platforms/harmony/transfer"
OUTPUT = ROOT / "docs/api.md"
BLOCK = r"/\*\*((?:(?!\*/).)*)\*/\s*"
LABELS = {"note": "说明", "warning": "注意", "pre": "前置条件", "return": "返回值",
          "returns": "返回值", "details": "详细说明", "see": "相关接口"}


def render(comment, params=()):
    """合并注释续行并核对参数名与顺序，避免签名变更后文档仍指向旧参数。"""
    lines, names = [], []
    for line in comment.strip().splitlines():
        line = re.sub(r"^\s*\*?\s*", "", line)
        if not line or line == "@file":
            lines.append("")
        elif line.startswith("@"):
            tag, _, value = line.partition(" ")
            tag, _, direction = tag[1:].partition("[")
            suffix = {"in]": "（输入）", "out]": "（输出）", "in,out]": "（输入输出）"}.get(direction, "")
            if tag in ("param", "retval"):
                key, _, text = value.partition(" ")
                if tag == "param":
                    if not names and lines and lines[-1]:
                        lines.append("")
                    names.append(key)
                elif not lines or not lines[-1].startswith("- `FT_"):
                    lines.extend(["", "**返回码**", ""])
                lines.append(f"- `{key}`{suffix}　{text}")
            elif tag == "brief":
                lines.extend([value, ""])
            elif tag == "par":
                lines.extend([f"**{value}**", ""])
            elif tag == "see":
                lines.extend(["", f"**相关接口**　[`{value}`](#{value})"])
            elif tag in LABELS:
                lines.extend(["", f"**{LABELS[tag]}**　{value}"])
            else:
                raise ValueError("未识别的文档标签 " + tag)
        elif lines and lines[-1]:
            lines[-1] += line
        else:
            lines.append(line)
    if list(params) != names:
        raise ValueError(f"注释参数 {names} 与签名 {list(params)} 不一致")
    return re.sub(r"\n{3,}", "\n\n", "\n".join(lines).strip())


def heading(name, path, source, position):
    line = source.count("\n", 0, position) + 1
    return f"### [{name}](../{path.relative_to(ROOT).as_posix()}#L{line})"


def arkts():
    path = HAR / "Index.ets"
    source = path.read_text()
    yield "## HarmonyOS ArkTS"
    yield "从 `aws-s3-file-transfer` 导入以下类和类型。完整示例见[接入说明](../platforms/harmony/README.md)。"
    # 同步导出字符串联合类型，使回调参数的所有合法状态都能从 API 页面直接查到。
    aliases = list(re.finditer(BLOCK + r"export type (\w+) = ([^;]+);", source, re.S))
    if len(aliases) != len(re.findall(r"^export type ", source, re.M)):
        raise ValueError("ArkTS 类型别名缺少注释或声明格式发生变化")
    for alias in aliases:
        comment, name, values = alias.groups()
        yield heading(name, path, source, alias.start())
        yield f"```ts\nexport type {name} = {values};\n```"
        yield render(comment)
    count = 0
    for cls in re.finditer(BLOCK + r"export class (\w+) \{(.*?)\n\}", source, re.S):
        comment, name, body = cls.groups()
        yield heading(name, path, source, cls.start())
        yield render(comment)
        # 公开方法既有静态入口也有实例入口。续签回调拥有独立的一对括号。
        pattern = BLOCK + r"((?:static |async )?)(\w+)\(((?:[^()]|\([^()]*\))*)\): (Promise<[^>]+>|\(\) => void|number|boolean|void|TransferStats|ManagedTask|TransferTicket)"
        for method in re.finditer(pattern, body, re.S):
            text, qualifier, method_name, args, result = method.groups()
            count += 1
            yield f"#### {name}.{method_name}"
            yield f"```ts\n{qualifier}{method_name}({args}): {result}\n```"
            yield render(text, [p.strip().split(":")[0].rstrip("?") for p in args.split(",") if p.strip()])
    classes = re.findall(r"^export class \w+ \{(.*?)\n\}", source, re.M | re.S)
    expected = sum(len(re.findall(r"^  (?:(?:static|async) )?\w+\(", body, re.M)) for body in classes)
    if count != expected or count == 0:
        raise ValueError("ArkTS 方法缺少注释或声明格式发生变化")
    # ArkTS 队列的进度类型在公开入口扩展原生类型，校验时也要覆盖这部分字段。
    for path in [path, *sorted((HAR / "src/main/cpp/types").glob("*/Index.d.ts"))]:
        source = path.read_text()
        for cls in re.finditer(BLOCK + r"export interface (\w+)(?: extends (\w+))? \{(.*?)\n\}", source, re.S):
            comment, name, base, body = cls.groups()
            yield heading(name, path, source, cls.start())
            yield render(comment)
            if base:
                yield f"继承 `{base}` 的全部字段，并增加下列属性。"
            rows = ["| 属性 | 类型 | 说明 |", "| --- | --- | --- |"]
            for field in re.finditer(BLOCK + r"readonly (\w+\??): ([^;]+);", body, re.S):
                text, key, kind = field.groups()
                kind = kind.replace("|", r"\|")
                rows.append(f"| `{key}` | `{kind}` | {render(text)} |")
            if len(rows) != 2 + body.count("readonly "):
                raise ValueError(f"{name} 字段缺少文档注释")
            yield "\n".join(rows)


def struct_fields(body):
    # 字段保留完整声明，避免将指针、数组或只读限定符误写成不同类型。
    rows = ["| C 字段声明 | 含义 |", "| --- | --- |"]
    pattern = re.compile(r"\s*(?:" + BLOCK + r")?([\w *\[\]]+;)(?:[ \t]*/\*\*< (.*?) \*/)?", re.S)
    remaining = body.strip()
    while remaining:
        item = pattern.match(remaining)
        if not item or not (item[1] or item[3]):
            raise ValueError("结构体字段注释缺失或格式不支持")
        text = render(item[1] or item[3]).replace("\n\n", "<br>")
        rows.append(f"| `{item[2].strip()}` | {text} |")
        remaining = remaining[item.end():].strip()
    return "\n".join(rows)


def c_api(path):
    source = path.read_text()
    yield f"## C 接口 · [{path.name}](../include/{path.name})"
    yield render(re.match(BLOCK, source, re.S).group(1))
    functions = re.findall(r"^FT_PUBLIC \w+ (ft_\w+)\(", source, re.M)
    yield " · ".join(f"[`{name}`](#{name})" for name in functions)
    for decl in re.finditer(BLOCK + r"(typedef void \(\*(ft_\w+)\)\(([^)]*)\);)", source, re.S):
        comment, code, name, args = decl.groups()
        yield heading(name, path, source, decl.start())
        yield f"```c\n{code}\n```"
        yield render(comment, [re.search(r"\w+$", p.strip()).group() for p in args.split(",")])
    for decl in re.finditer(BLOCK + r"(typedef struct \{.*?\} (ft_\w+);)", source, re.S):
        comment, code, name = decl.groups()
        yield heading(name, path, source, decl.start())
        yield render(comment)
        yield struct_fields(code.split("{", 1)[1].rsplit("}", 1)[0])
    for name, value in re.findall(r"^#define (FT_ABI_VERSION|FT_SMALL_OBJECT_MAX|FT_MAX_CONCURRENT_(?:FILES|PARTS|REQUESTS)) (.+)", source, re.M):
        yield f"**{name}**　`{value}`"
    rows = re.findall(r"^\s+(FT_\w+) = (\d+),?\s*/\*\*< (.+?) \*/", source, re.M)
    if rows:
        yield "| 常量 | 数值 | 含义 |\n| --- | ---: | --- |\n" + "\n".join(
            f"| `{name}` | {number} | {value} |" for name, number, value in rows)
    count = 0
    for func in re.finditer(BLOCK + r"FT_PUBLIC (\w+ (ft_\w+)\(([^)]*)\);)", source, re.S):
        comment, signature, name, args = func.groups()
        names = [] if args == "void" else [re.search(r"\w+$", p.strip()).group() for p in args.split(",")]
        yield f'<a id="{name}"></a>'
        yield heading(name, path, source, func.start())
        # 展示函数原型时已去掉导出宏，续行相应左移。
        signature = signature.replace("\n" + " " * len("FT_PUBLIC "), "\n")
        yield f"```c\n{signature}\n```"
        yield render(comment, names)
        count += 1
    if count == 0 or count != len(re.findall(r"^FT_PUBLIC ", source, re.M)):
        raise ValueError(f"{path.name} 函数缺少注释或声明格式发生变化")


def generate():
    sections = ["# S3 文件传输 API 参考", "由 `python3 -B docs/generate-api.py` 生成。修改接口时请同步更新源码中的中文注释。",
                "当前为预览版。分片传输自动使用 SDK 的任务库，小对象整文件传输不创建任务。"]
    anchors = {"file_transfer.h": "c-store", "file_transfer_s3.h": "c-s3",
               "file_transfer_multipart.h": "c-multipart"}
    sections.append("[ArkTS](#harmonyos-arkts) · [C 任务库](#c-store) · [C 分片传输](#c-multipart) · [C 小对象传输](#c-s3)")
    sections.extend(arkts())
    for path in sorted((ROOT / "include").glob("*.h")):
        anchor = anchors[path.name]
        sections.append(f'<a id="{anchor}"></a>')
        sections.extend(c_api(path))
    return "\n\n".join(sections) + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="检查 API 参考是否与源码一致")
    if parser.parse_args().check:
        if not OUTPUT.exists() or OUTPUT.read_text() != generate():
            raise SystemExit("文档已过期，请运行 python3 -B docs/generate-api.py")
    else:
        OUTPUT.write_text(generate())
        print(OUTPUT.relative_to(ROOT))
