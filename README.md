# compress

Decompression of xz, Zstandard and bzip2 streams for Foundation programs on Linux, done by liblzma,
libzstd and libbz2 through a small C file.

| Use | Functions |
| --- | --- |
| Whole buffers | `Decompress` |
| A piece at a time | `NewDecompressor`, `Decompressor.Feed`, `Decompressor.Finish` |
| Format from a file name | `FormatOf` |

Streams that follow one another read as one in every format, as `xz -d`, `zstd -d` and `bzip2 -d`
read them. A stream that stops before its end is `Corrupt`. `Decompress` takes a limit and refuses
a stream that would make more than that; `NewDecompressor` takes one too, or 0 for none.

For gzip, zlib and bare deflate use `flate`.

## Use

```
dependency compress ^0.1.0 registry foundation
```

```foundation
import compress
import std.bytes

fn unpacked(data bytes.Bytes) Result<own bytes.Bytes, compress.Error> {
    compress.Decompress(.Xz, data, 268435456)
}
```

## License

MIT OR Apache-2.0.
