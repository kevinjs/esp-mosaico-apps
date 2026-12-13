# esp-mosaico-apps

ESP-Mosaico (ESP32-S31) 应用集合。一个仓库装多个 app：每个 app 是 `apps/<name>/`
下的一个独立 ESP-IDF 工程，`build/`、`managed_components/`、`sdkconfig` 各自独立；
Git、编辑器配置、pre-commit 与质量策略在仓库根共享。

```
apps/rhythm_marble/   律动弹珠（音乐律动 + 弹珠游戏），当前唯一 app
AGENTS.md             应用开发约定（组件边界、共享配置、凭据处理）
tools/quality/        pre-commit 用的格式/静态检查配置
```

## 依赖的工作区

这些 app 只能放在 esp-mosaico-vibe 工作区的 `projects/` 下构建，因为：

- ESP-IDF 由工作区固定（`7b9cc1ac79f8…`，要求 `>=6.2.0`，target `esp32s31`）；
- `apps/<app>/CMakeLists.txt` 的 `MOSAICO_UTILS_ROOT` / `MOSAICO_BSP_ROOT` 是
  `../../../../submodule/…`（从 app 根上溯四层到工作区根）；
  `main/idf_component.yml` 的 `override_path` 相对 `main/` 解析，是五层
  `../../../../../submodule/…`。

换言之本目录必须位于 `<workspace>/projects/esp_mosaico_apps/apps/<name>/`。

## 构建与安装（在工作区根目录执行）

```sh
python mosaico.py doctor
python mosaico.py project sim --project projects/esp_mosaico_apps/apps/rhythm_marble --interactive
python mosaico.py recover
python mosaico.py iris system-update --project projects/esp_mosaico_apps/apps/rhythm_marble
```

`mosaico.py` 的自动发现只扫描 `projects/*` 一层，容器里的 app 不会被自动选中，
所以 `--project projects/esp_mosaico_apps/apps/<name>` 必须显式给出。
`system-update` 用于新 app 或资源/布局变化；分区表和资源不变时的纯代码更新用
`app-update`。首次安装到空白/状态不明的设备前先跑 `recover`。
设备操作一律走 `mosaico.py`，不要用 `idf.py flash`。

## 只用 idf.py 编译验证（PowerShell）

工作区不提供 `export.ps1` 之外的临时环境，且 PowerShell 执行策略会拦截
`install.ps1`，所以直接导出环境变量：

```powershell
$env:IDF_PATH='C:\esp\v6.2\esp-idf'
$py='C:\Espressif\python_env\idf6.2_py3.12_env\Scripts\python.exe'
$marker = '%' + 'PATH%'
$lines = & $py C:\esp\v6.2\esp-idf\tools\idf_tools.py export --format key-value
foreach ($l in $lines) { $i=$l.IndexOf('='); if ($i -gt 0) { $k=$l.Substring(0,$i); $v=$l.Substring($i+1); if ($k -eq 'PATH') { $env:PATH = $v.Replace($marker, $env:PATH) } else { Set-Item -Path "env:$k" -Value $v } } }
$env:PATH = 'C:\Program Files\Git\cmd;' + $env:PATH
$env:IDF_CONFIGDEP_ENABLE='0'
& $py C:\esp\v6.2\esp-idf\tools\idf.py -C d:\code\esp32_learning\esp-mosaico-vibe\projects\esp_mosaico_apps\apps\rhythm_marble --no-configdep build
```

必须在 PowerShell 里跑；Git Bash 下 IDF 会报 `MSys/Mingw is not supported`。
`IDF_CONFIGDEP_ENABLE=0` 见下面的坑 1（`mosaico.py` 自己会设置，手敲 `idf.py` 时要自己加）。

## 已知坑

1. **6.2 新增的 `esp-idf-configdep` 在 Windows 上会随机失败。**
   报错 `utils.c:64: in touch_file: cannot create '…\build\config\…\*.cdep': Permission denied (13)`，
   原因是它并发创建嵌套 `.cdep` 路径时存在竞争。规避：`IDF_CONFIGDEP_ENABLE=0`
   或 `idf.py --no-configdep`。走 `mosaico.py` 时 `host.py` 已在 Windows 上默认关闭。
2. **bootloader 体积卡在上限。** 保留布局把分区表钉在 0x8000，bootloader 上限 0x6000；
   6.2 下会到 0x6120 而构建失败。`sdkconfig.defaults` 里关掉
   `CONFIG_BOOTLOADER_REGION_PROTECTION_ENABLE` 后为 0x5fd0，只剩 48 字节余量。
   再新增任何 bootloader 功能（日志级别、自定义代码）前先确认体积。
3. **相对路径深度。** 模板按 `projects/<app>/` 生成：`CMakeLists.txt` 上溯两层
   （`../../submodule`），`main/idf_component.yml` 上溯三层（相对 `main/` 解析）。
   放进 `apps/<name>/` 后各加两层：`CMakeLists.txt` 用四层，`main/idf_component.yml`
   用五层。层级算错时症状是组件管理器报
   `override_path … does not point to a directory`，路径里会多出一层 `projects/`。
4. **质量检查的适用范围。** 根目录 `tools/quality` 的 pre-commit 钩子以仓库根为
   应用根运行，`components` 前缀检查只覆盖根级 `components/`（本仓库为 app 级
   `components/`，该检查等于空转）。单 app 的 cppcheck 用
   `python ../../submodule/esp-mosaico-utils/mosaico-tools/tools/quality/check_project.py cppcheck --compile-commands apps/rhythm_marble/build/compile_commands.json`。

## 新增 app

1. 复制 `apps/rhythm_marble` 为 `apps/<new_name>`。
2. 改 `apps/<new_name>/CMakeLists.txt` 的 `project(<new_name> …)`、`main/main.c` 的
   `TAG`、`sdkconfig.application.defaults` 的 `CONFIG_ESP_IRIS_USB_PRODUCT`。
3. 保留 `sdkconfig.defaults` 里的 bootloader 关闭项，并按上一条修正相对路径深度。
4. 用 `--project projects/esp_mosaico_apps/apps/<new_name>` 构建与安装。
