# Third-party code

## Included in this repository

| Files | From | License |
|-------|------|---------|
| `src/hle/audio/xma_decoder.cpp`, `xma_decoder.h`, `xma_tables.h` | XMA (WMA Pro) decoder based on [FFmpeg](https://ffmpeg.org/) `libavcodec/wmaprodec.c`, `wmaprodata.h`, `wma.c`, `libavutil/float_dsp.c`, `libavcodec/sinewin_tablegen.h`; reduced to XMA and adapted (see the file headers) | LGPL-2.1-or-later |

| `src/shader/dxil/` (the DXIL writer) | Our own code. Its numbering and layouts (DXIL opcodes, enums, shader flags and their feature-info projection, metadata tags, the PSV0 and signature part layouts) follow the [DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler) sources and `docs/DXIL.rst`; `dxil_hash_retail` re-implements the container hash of `lib/DxilHash/DxilHash.cpp` (MD5 rounds with DXC's final block) | University of Illinois/NCSA (notice below) |

These files keep their original license. Their headers name the authors and list what was changed.

### DirectXShaderCompiler notice

Copyright (C) Microsoft Corporation. All rights reserved. Based on LLVM, Copyright (c) 2003-2015 University of
Illinois at Urbana-Champaign. Distributed under the University of Illinois/NCSA Open Source License:

> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal with the Software without restriction, including without limitation
> the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
> permit persons to whom the Software is furnished to do so, subject to the following conditions:
>
> - Redistributions of source code must retain the above copyright notice, this list of conditions and the following
>   disclaimers.
> - Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the
>   following disclaimers in the documentation and/or other materials provided with the distribution.
> - Neither the names of the LLVM Team, University of Illinois at Urbana-Champaign, nor the names of its contributors
>   may be used to endorse or promote products derived from this Software without specific prior written permission.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
> WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> CONTRIBUTORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
> CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
> WITH THE SOFTWARE.

## Fetched at build time

| Dependency | Used for | License |
|------------|----------|---------|
| [libdeflate](https://github.com/ebiggers/libdeflate) | zlib/deflate decompression for DirectStorage requests | MIT |
| [Opus](https://github.com/xiph/opus) | Opus decoding (XApu) | BSD-3-Clause |
| [AMD addrlib](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/amd/addrlib) (Mesa) | GPU surface tiling | MIT |
| Microsoft.Direct3D.D3D12 (Agility SDK) | Direct3D 12 runtime | Microsoft redistributable license |
| Microsoft.Direct3D.DirectStorage | DirectStorage runtime | Microsoft redistributable license |
| Microsoft.Direct3D.DXC | Shader compiler | Microsoft redistributable license / University of Illinois NCSA |
