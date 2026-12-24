# CIE 1931 2° colour-matching function data

The numeric table in `cie_1931_2deg_data.h` is a C++ representation of the CIE dataset:

- **Title:** Colour-matching functions of CIE 1931 standard colorimetric observer
- **Publisher:** International Commission on Illumination (CIE), Vienna
- **Year / edition:** 2019; CIE 018:2019, Table 6; ISO/CIE 11664-1:2019
- **Dataset DOI:** https://doi.org/10.25039/CIE.DS.xvudnb9b
- **Official file:** https://files.cie.co.at/Publications-datasets/CIE_xyz_1931_2deg.csv
- **Coverage:** 360–830 nm inclusive, 1 nm sampling, CIE 1931 2° observer
- **Official SHA-256:** `fa663e3535a7e0763a745993a1f0a192eb0275ac46ad2d1befd7626841e713c1`
- **Official MD5:** `17cca777db64b17170f06f67ce9d3ab7`

The wavelength column is represented by the array index (index 0 = 360 nm); the three published x̄/ȳ/z̄ values are retained as decimal literals. The table is not an analytic fit or a resampled approximation.

**License:** Creative Commons Attribution-ShareAlike 4.0 International (CC BY-SA 4.0):
https://creativecommons.org/licenses/by-sa/4.0/

Attribution: CIE 2019, *Colour-matching functions of CIE 1931 standard colorimetric observer*, International Commission on Illumination (CIE), Vienna, DOI 10.25039/CIE.DS.xvudnb9b.

Changes: the original CSV's wavelength column is implicit in the array index and its three numeric columns are represented as C++ double literals. The data values and 1 nm sample order are otherwise retained.
