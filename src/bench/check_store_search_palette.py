"""Check pixels from the real search EDIT against the very same glass without a field."""
import sys
from pathlib import Path

import numpy as np
from PIL import Image


def verify(folder):
    records = (folder / 'colors.txt').read_text().splitlines()
    assert len(records) == 6, records
    for record in records:
        fields = record.split()
        i, left, top, right, bottom, fl, ft, fr, fb = map(int, fields[:9])
        alpha, backend = float(fields[9]), int(fields[10])
        assert bool(backend) == ('native' not in folder.name)
        def load(state):
            with Image.open(folder / f'{i}-{state}.png') as im:
                return np.asarray(im.convert('RGB'), dtype=np.int16)
        ref, idle, typed, selected, blurred = map(load, ('reference','idle','typed','selected','blurred'))
        # Both the EDIT's empty right half and the part of the pill above it must
        # preserve the actual pattern, not just match one representative RGB.
        x0, x1 = (left + right)//2, right - 8
        blank = np.s_[ft+4:bottom-2, x0:x1]
        inner = np.s_[top:bottom,left+1:min(x0,left+140)]
        max_delta = max(int(np.abs(state[blank]-ref[blank]).max()) for state in (idle,typed,selected,blurred))
        variation = int(np.ptp(ref[blank],axis=(0,1)).max())
        def differing(a,b,area): return int((np.abs(a[area]-b[area]).max(axis=2)>12).sum())
        cue = differing(idle,ref,inner) if i<4 else differing(idle,typed,inner)
        typed_pixels = differing(typed,idle,inner)
        selection = differing(selected,typed,inner)
        release = differing(selected,blurred,inner)
        print(f'case={i} custom={backend} fillAlpha={alpha:g} backgroundVariation={variation} '
              f'maxGlassDelta={max_delta} cue={cue} typed={typed_pixels} selected={selection} blur={release}',flush=True)
        assert cue > 10 and typed_pixels > 10 and selection > 10
        if i<4:
            assert alpha == 0 and variation >= 5 and max_delta <= 2
        else:
            assert alpha == 1
        with Image.open(folder / f'{i}-idle.png') as image:
            image.crop((fl-8,ft-8,fr+8,fb+8)).save(folder / f'{i}-search.png')


if __name__ == '__main__':
    verify(Path(sys.argv[1]))