# SPDX-License-Identifier: MIT
# Normalized mean squared error of each file of logits against the first
import sys, numpy as np
a = np.fromfile(sys.argv[1], np.float32)
for f in sys.argv[2:]:
    b = np.fromfile(f, np.float32); e = ((a-b)**2).sum()/(a**2).sum()
    print(f'{f}: {len(b)} logits, finite {np.isfinite(b).all()}, error {e:.3e}, largest {abs(a-b).max():.3e} of {abs(a).max():.3e}')
