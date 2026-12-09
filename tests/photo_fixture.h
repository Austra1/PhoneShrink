#pragma once
#include <QByteArray>

// Two 2×1 frames with red/blue pixels in opposite orders. The first frame
// identifies a real GIF decode, not a generic format icon or placeholder.
inline QByteArray twoFrameGif() {
    return QByteArray::fromHex("47494638396102000100800000ff00000000ff"
        "21f904000a0000002c0000000002000100000202440a00"
        "21f904000a0000002c00000000020001000002024c0a003b");
}

// Use legal GIF Comment Extensions, not padding after the end marker. Put
// comments on both sides of the first useful image to exercise ranged reads.
inline QByteArray previewGif(qsizetype tailMiB, bool delayed) {
    const auto source=twoFrameGif();
    auto gif=source.first(19);
    const auto comments=[&](int blocks) {
        gif+="\x21\xfe";
        const auto block=QByteArray(1,'\xff')+QByteArray(255,'x');
        for (int i=0; i<blocks; ++i) gif+=block;
        gif+='\0';
    };
    if (delayed) {
        gif+=QByteArray::fromHex("21f904010a0000002c0000000002000100000202040a00");
        comments(2400); // 600 KiB separates frame 1 (transparent) from frame 2.
    }
    gif+=source.sliced(19,23);
    comments(int(tailMiB*4096));
    gif+=source.sliced(42);
    return gif;
}
