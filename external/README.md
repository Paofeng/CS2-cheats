# external —— 外部主程序

`ConsoleApplication1.cpp`：ESP 覆盖层 + 控制面板（8 页）+ 自瞄/压枪/触发判定线程 + 地图几何掩体判断 + 自动注入 `dll-single.dll`。

- 使用说明、构建方式、目录结构：见根目录 [README.md](../README.md)
- 逆向结论与偏移笔记：见根目录 [逆向笔记-工具版.md](../逆向笔记-工具版.md)

## 编译

用 VS 打开 `CS2-All.slnx`（Release | x64），或：

```powershell
msbuild ConsoleApplication1.vcxproj /p:Configuration=Release /p:Platform=x64
```

产物 `x64\Release\ConsoleApplication1.exe`，复制到仓库根的 `x64\Release\` 运行（需同目录有 `dll-single.dll`、`cs2-dumper.exe`、`config\mesh_dump.exe`）。
