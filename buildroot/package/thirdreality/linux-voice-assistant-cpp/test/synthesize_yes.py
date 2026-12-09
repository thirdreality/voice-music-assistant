"""Create a fixed short English reply in the isolated simulation directory."""
import ctypes


def main():
    flite = ctypes.CDLL("libflite.so.1", mode=ctypes.RTLD_GLOBAL)
    kal = ctypes.CDLL("libflite_cmu_us_kal.so.1")
    flite.flite_init()
    kal.register_cmu_us_kal.argtypes = [ctypes.c_char_p]
    kal.register_cmu_us_kal.restype = ctypes.c_void_p
    voice = kal.register_cmu_us_kal(None)
    flite.flite_text_to_speech.argtypes = [ctypes.c_char_p, ctypes.c_void_p, ctypes.c_char_p]
    flite.flite_text_to_speech.restype = ctypes.c_float
    if not voice or flite.flite_text_to_speech(b"yes", voice, b"/tmp/yes.wav") <= 0:
        raise RuntimeError("could not synthesize test reply")


if __name__ == "__main__":
    main()
