use std::{mem::ManuallyDrop, sync::mpsc};

use anyhow::Result;

type Job = Box<dyn FnOnce(&hel::Handle) + Send>;

pub struct VcpuThread {
    jobs: mpsc::Sender<Job>,
}

impl VcpuThread {
    pub fn spawn(vcpu: &hel::Handle) -> Result<Self> {
        // hel::Handle is not Send; pass the raw value of a duplicate to the thread.
        let raw = ManuallyDrop::new(vcpu.clone_handle()?).handle();
        let (jobs, receiver) = mpsc::channel::<Job>();
        std::thread::spawn(move || {
            // SAFETY: We own the duplicated handle.
            let vcpu = unsafe { hel::Handle::from_raw(raw) };
            // The loop ends once the VcpuThread is dropped.
            while let Ok(job) = receiver.recv() {
                job(&vcpu);
            }
        });
        Ok(Self { jobs })
    }

    /// Runs `f` on the vCPU thread and returns its result.
    pub async fn call<R: Send + 'static>(
        &self,
        f: impl FnOnce(&hel::Handle) -> R + Send + 'static,
    ) -> R {
        let (sender, receiver) = async_channel::bounded(1);
        self.jobs
            .send(Box::new(move |vcpu| {
                // The receiver is gone if the caller's future was dropped.
                let _ = sender.send_blocking(f(vcpu));
            }))
            .expect("vCPU thread exited");
        receiver.recv().await.expect("vCPU thread dropped the job")
    }
}
