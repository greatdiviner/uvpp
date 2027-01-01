#!/usr/bin/env python3
"""compose 编排静态校验（PLAN-SIGNALING §14 L9）。

这台 CI 不装 docker，所以 compose 文件只能"静态"校验。查三件容易腐化的事：

1. **命令行里的每个 `--flag` 都真的存在**：从 `apps/uvppd/main.cc` 里扒出它认识的开关，
   compose 里写错的拼写（`--admin-lisen`）在这里就该红，而不是部署时才发现。
2. **`dockerfile:` 指向的文件真的在**，构建上下文里也有 `CMakeLists.txt`。
3. **多节点的 `--redis-url` 一致**：这一层的"多节点"全靠共享同一套 `sig:*` 键，节点各连一个
   Redis 就成了两台互不相干的机器——这类错误在运行时只表现为"接管从来不发生"，很难查。

退出码：0 = OK；1 = 有违规（逐条打印）。
"""

import pathlib
import re
import sys

try:
    import yaml
except ImportError:  # pragma: no cover - CI 环境没装 pyyaml 时跳过而不是误报
    print("compose check: skipped (pyyaml not installed)")
    raise SystemExit(0)

ROOT = pathlib.Path(__file__).resolve().parents[2]
COMPOSE = ROOT / "deploy" / "compose" / "docker-compose.yml"
MAIN = ROOT / "apps" / "uvppd" / "main.cc"

FLAG_RE = re.compile(r'"(--[a-z0-9][a-z0-9-]*)"')


def known_flags() -> set[str]:
    return set(FLAG_RE.findall(MAIN.read_text(encoding="utf-8")))


def main() -> int:
    if not COMPOSE.exists():
        print(f"compose check: FAIL ({COMPOSE} is missing)")
        return 1

    problems: list[str] = []
    flags = known_flags()
    if not flags:
        print("compose check: FAIL (no flags parsed out of apps/uvppd/main.cc)")
        return 1

    document = yaml.safe_load(COMPOSE.read_text(encoding="utf-8"))
    services = document.get("services") or {}
    if not services:
        problems.append("compose has no services")

    redis_urls: dict[str, str] = {}
    nodes = 0

    for name, service in services.items():
        build = service.get("build")
        if build:
            context = (COMPOSE.parent / build.get("context", ".")).resolve()
            # `dockerfile:` 是相对**构建上下文**解析的，不是相对 compose 文件。
            dockerfile = (context / build.get("dockerfile", "Dockerfile")).resolve()
            if not context.exists():
                problems.append(f"{name}: build context {context} does not exist")
            elif not (context / "CMakeLists.txt").exists():
                problems.append(f"{name}: build context {context} has no CMakeLists.txt")
            if not dockerfile.exists():
                problems.append(f"{name}: dockerfile {dockerfile} does not exist")

        if not build:
            # 只有"从本仓库构建出来"的服务才是 uvppd 节点；redis 之类的旁路服务跳过。
            continue

        command = service.get("command") or []
        if isinstance(command, str):
            command = command.split()
        node_flags = [arg for arg in command if arg.startswith("--")]
        if not node_flags:
            problems.append(f"{name}: build service with no command")
            continue
        nodes += 1

        for arg in node_flags:
            flag = arg.split("=", 1)[0]
            if flag not in flags:
                problems.append(f"{name}: unknown uvppd flag {flag}")

        values = {arg.split("=", 1)[0]: arg.split("=", 1)[1] for arg in node_flags if "=" in arg}
        if "--redis-url" in values:
            redis_urls[name] = values["--redis-url"]
        else:
            problems.append(f"{name}: no --redis-url (multi-node needs shared sig:* state)")

        for required in ("--node-id", "--admin-listen"):
            if required not in values:
                problems.append(f"{name}: missing {required}")

    if nodes < 2:
        problems.append(f"compose defines {nodes} uvppd node(s); L9 wants at least 2")
    if len(set(redis_urls.values())) > 1:
        problems.append("nodes disagree on --redis-url: " + repr(redis_urls))

    if problems:
        print("compose check: FAIL")
        for problem in problems:
            print(f"  - {problem}")
        return 1

    print(f"compose check: OK ({nodes} node(s), {len(flags)} known flags, redis {redis_urls})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
