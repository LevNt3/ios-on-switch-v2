"""24B119 JavaScriptCore in-place CPU feature-probe fixes (disable runtime-checked ARMv8.1+ features on Cortex-A57)."""

_JSC_DYLIB = "/System/Library/Frameworks/JavaScriptCore.framework/JavaScriptCore"

def jsc_24b119_inplace():
    return [
        # JSC::isARM64E_FPAC(): mov w0, #0; ret
        "%s __ZN3JSC13isARM64E_FPACEv 0 0 b0286d08,910ac108 52800000,d65f03c0" % _JSC_DYLIB,
        # JSC::MacroAssemblerARM64::collectCPUFeatures():
        # Store Clear (1) into FEAT_FP16 (+0x5b0), FEAT_DotProd (+0x5b4), FEAT_FRINTTS (+0x5b8),
        # FEAT_SHA3 (+0x5bc), FEAT_LSE (+0x5c0) on page 0x1eba82000 and FEAT_JSCVT (+0x728) on page 0x1ee630000.
        "%s __ZN3JSC19MacroAssemblerARM6418collectCPUFeaturesEv 0 0 %s %s" % (
            _JSC_DYLIB,
            "d0283f08,910aa108,f8bfc108,b100051f,54000280,d503237f,d100c3ff,a9027bfd,910083fd,91003fe8",
            "f0283ee8,52800029,b905b109,b905b509,b905b909,b905bd09,b905c109,90299c68,b9072909,d65f03c0",
        ),
    ]
