# Build Instructions

## libse-thales Library

### Build
```bash
cd libse-thales #(or not)
cmake . -DLEGACY=ON/OFF -DMULTI_THREADING=ON/OFF
make
```

### Clean
```bash
make clean_all
```

---

## SecureElement HAL

### Configuration

**Default mode:** GP-SPI

#### GP Mode Configuration
Edit `aidl/Android.bp`:
````
comment `libse_variant` block for libse-thales-legacy
uncomment `libse_variant` block for libse-thales
```

#### Legacy Mode Configuration
Edit `aidl/Android.bp`:
```
comment `libse_variant` block for libse-thales
uncomment `libse_variant` block for libse-thales-legacy
```


### Clean all

#### Clean HAL + library
```bash
make clean_all
```
