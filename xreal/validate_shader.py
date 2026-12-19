#!/usr/bin/env python3
"""Compile the production shader with real Vulkan GLSL tools before shipping."""
import json
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'xreal/resources/xreal.glsl').read_text()
# PARAM bodies contain default values for mpv's preprocessor, not GLSL.
shader = source[source.index('//!HOOK MAIN'):]
# mpv turns every //!PARAM into a uniform; build the block from the shader
# itself so a new parameter can't drift out of the validator.
params = []
lines = source[:source.index('//!HOOK MAIN')].splitlines()
for i, line in enumerate(lines):
    if not line.startswith('//!PARAM '):
        continue
    name = line.split()[1]
    kind = 'float'
    if i + 1 < len(lines) and lines[i + 1].startswith('//!TYPE '):
        kind = lines[i + 1].split()[-1]
    if kind not in ('int', 'uint', 'float'):
        raise SystemExit(f'unsupported PARAM type for {name}: {kind}')
    params.append(f'    {kind} {name};')
if not params:
    raise SystemExit('no //!PARAM declarations found')
header = '''#version 450
layout(location=0) in vec2 texcoord;
layout(location=0) out vec4 color;
layout(binding=0) uniform sampler2D source;
layout(binding=1) uniform Parameters {
''' + '\n'.join(params) + '''
};
#define HOOKED_pos texcoord
#define HOOKED_size vec2(8192.0, 4096.0)
vec4 HOOKED_tex(vec2 position) { return texture(source, position); }
'''
with tempfile.TemporaryDirectory(prefix='xreal-glsl-', dir='/tmp') as directory:
    path = Path(directory) / 'xreal.frag'
    path.write_text(header + shader + '\nvoid main() { color = hook(); }\n')
    subprocess.run(['glslc', '-fshader-stage=frag', '-O', str(path), '-o', str(path.with_suffix('.spv'))], check=True)
out = ROOT / 'xreal/test-output'
out.mkdir(exist_ok=True)
(out / 'shader-validation.json').write_text(json.dumps({'passed': True, 'compiler': 'glslc',
    'target': 'Vulkan SPIR-V', 'shader': 'xreal.glsl', 'runtime_gpu_test': False}, indent=2))
print('PASS: stereo projection GLSL compiles to Vulkan SPIR-V')
