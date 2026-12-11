This build packages the fixes on this fork's `main` branch. See the [fork commits](https://github.com/{{REPO}}/commits/main/) for the changes and the [original project](https://github.com/IlyaMez/EldenringVR) for upstream documentation.

Download `{{ZIP}}`, extract it into a writable folder, and open **ERVR Launcher.exe**. The bundled launcher checks this fork for future releases.

## Verify the package

```
SHA256  {{SHA256}}
```

The [release workflow](https://github.com/{{REPO}}/actions/workflows/release.yml) builds the Windows package from the tagged commit. Verify its provenance with `gh attestation verify {{ZIP}} --repo {{REPO}}`.
