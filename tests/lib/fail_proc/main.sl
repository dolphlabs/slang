import "proc";
extern fn is_stopping() -> bool { return proc.shutdown_requested(); }
