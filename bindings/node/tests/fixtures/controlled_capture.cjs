// The test controls frame delivery and the acknowledgement from the capture thread.
let nextOpen;

exports.expectOpen = () => {
  nextOpen = Promise.withResolvers();
  return nextOpen.promise;
};

exports.startSpeechCapture = (request, onFrame) => {
  const closeRequested = Promise.withResolvers();
  const closeFinished = Promise.withResolvers();
  const session = {
    request,
    frame(samples) { onFrame(null, samples); },
    closeRequested: closeRequested.promise,
    finishClose: closeFinished.resolve,
    releases: 0,
  };
  nextOpen.resolve(session);
  return {
    releaseFrame() { session.releases++; },
    close(request) {
      closeRequested.resolve(request);
      return closeFinished.promise;
    },
  };
};
