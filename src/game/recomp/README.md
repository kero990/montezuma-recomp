# recomp/

`gen/` 是重编译生成的 C 代码的落点，**不在本仓库里**（`.gitignore` 排除了
`gen/*`，只跟踪 `gen/MANIFEST.sha256`）。

把它放成：

```
gen/
  recomp_funcs.h
  recomp_dispatch.c
  split/recomp_XXXX_YY.c     410 个
```

然后校验：

```sh
python3 tools/verify_gen.py
```

原因、结构、以及 `MONTEZUMA_GEN_DIR` 等构建开关见 `docs/RECOMPILED_CODE.md`。
