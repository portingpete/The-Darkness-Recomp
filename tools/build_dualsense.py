"""Build the Rust HID backend using the shared Windows static library driver."""
from build_rust_static import main


if __name__ == '__main__':
    main('dualsense')
